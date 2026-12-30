#!/usr/bin/env python3
"""Formatter contracts. Run: python3 tests/tooling/formatter_tests.py build/neura.

--standalone supports a small formatter-only development harness.
"""

import argparse
import os
import pathlib
import stat
import subprocess
import sys
import tempfile
import unittest


parser = argparse.ArgumentParser()
parser.add_argument("binary", type=pathlib.Path)
parser.add_argument("--standalone", action="store_true")
arguments, unittest_arguments = parser.parse_known_args()
COMMAND = [str(arguments.binary.resolve())] + ([] if arguments.standalone else ["fmt"])


def execute(*flags, source=None):
    return subprocess.run(COMMAND + list(flags), input=source, capture_output=True, timeout=20)


def can_symlink(directory):
    """Whether this process may create symbolic links (on Windows, Developer
    Mode or the privilege to create them)."""
    probe = pathlib.Path(directory) / 'symlink-probe'
    try:
        probe.symlink_to(pathlib.Path(directory) / 'missing')
    except OSError:
        return False
    probe.unlink()
    return True


class FormatterTests(unittest.TestCase):
    def formatted(self, source, *flags):
        original = source.encode() if isinstance(source, str) else source
        result = execute("--stdin", "--stdin-filepath", "format-contract.nra", *flags, source=original)
        self.assertEqual(result.returncode, 0, result.stderr.decode(errors="replace"))
        repeated = execute("--stdin", "--stdin-filepath", "format-contract.nra", *flags, source=result.stdout)
        self.assertEqual(repeated.returncode, 0, repeated.stderr.decode(errors="replace"))
        self.assertEqual(repeated.stdout, result.stdout, "formatting must be idempotent")
        return result.stdout.decode()

    def test_binary_spacing_and_final_newline(self):
        self.assertEqual(self.formatted("let count=1;"), "let count = 1;\n")
        self.assertEqual(self.formatted(""), "")

    def test_modifiers_in_canonical_order(self):
        # docs/lang/CoreLanguage.md, Modifiers: the parser reads modifiers in
        # any order and the formatter writes the canonical one, keeping each
        # word a word and a tag a tag.
        source = """static export let made: int = 0;
sealed let Shape = class (
    override export let sides = func -> int => 4;
);
synchronized let Counter = class ();
extension export const shout = func(text: string) -> string => text;
sealed let Kept = class ();
"""
        self.assertEqual(self.formatted(source), """export static let made: int = 0;
sealed let Shape = class (
    export override let sides = func -> int => 4;
);
synchronized let Counter = class ();
export extension const shout = func(text: string) -> string => text;
sealed let Kept = class ();
""")

    def test_import_statements(self):
        # docs/lang/Modules.md, Imports: a list of names stays on one line
        # when written so, and otherwise has one name per line and a
        # trailing ','; `from` stays on the line of its '}'.
        source = """import   Std.Io.Console ;
import Std.Io.Console as   console;
import *   from Std.Time.*;
import {Clock as Watch,Zero} from Std.Time.Clock;
import {
Clock as Wall,
Zero as Z
}
from Std.Time.Clock;
import extensions from App.Words;
import c( "m.h" , "libm.a" ) as m;
import "lib.nir" . Helpers;
"""
        self.assertEqual(self.formatted(source), """import Std.Io.Console;
import Std.Io.Console as console;
import * from Std.Time.*;
import { Clock as Watch, Zero } from Std.Time.Clock;
import {
    Clock as Wall,
    Zero as Z,
} from Std.Time.Clock;
import extensions from App.Words;
import c("m.h", "libm.a") as m;
import "lib.nir".Helpers;
""")

    def test_negated_type_test(self):
        # docs/lang/Expressions.md, Type tests: `!is` is one operator, written
        # with a space before '!' and none between '!' and 'is'; a '!' in
        # its subject stays a prefix operator. A comment or a line break
        # after it is kept.
        self.assertEqual(self.formatted("let a = f( !b )!is  T;\n"), "let a = f(!b) !is T;\n")
        self.assertIn("if (x !is t: T) {", self.formatted("const f = func(x: S) {\n    if (x!is t:T) {\n        return;\n    }\n};\n"))
        formatted = self.formatted("let a = x !is // why\n    T;\n")
        self.assertIn("x !is // why\n", formatted)
        self.assertIn("T;", formatted)
        formatted = self.formatted("let a = x\n    !is T;\n")
        self.assertIn("!is T;", formatted)

    def test_bang_spacing(self):
        # docs/lang/CoreLanguage.md, Negation: `!` touches its operand, a
        # group, a doubled `!` and an indexed list literal included, as the
        # retired `not` cases did before the rewrite.
        source = """let Shape=class();let Circle=class:Shape();
const f=func(a:bool,b:bool,s:Shape)->bool=>! a||! (a&&b)||! !b||!a||s !is   Circle;
const g=func(a:bool)->bool=>! [a][0];
const h=func(x:bool)->bool=>!(x)&&!![x][0];"""
        formatted = self.formatted(source)
        self.assertIn('=> !a || !(a && b) || !!b || !a || s !is Circle;', formatted)
        self.assertIn('=> ![a][0];', formatted)
        self.assertIn('=> !(x) && !![x][0];', formatted)

    def test_if_expressions(self):
        # docs/lang/CoreLanguage.md, Conditional values: an 'if' expression
        # is spaced as an 'if' statement's head, its first arm follows the
        # condition's ')' after a space even when it begins with '(' or '[',
        # and a braced range in parentheses stays inline. A comment or a
        # line break inside it is kept.
        self.assertEqual(self.formatted("let a=if(c)x else if(d)[y][0] else(z);\n"),
                         "let a = if (c) x else if (d) [y][0] else (z);\n")
        self.assertEqual(self.formatted("let r=if (c)({0 .. 3}) else ({1 .. 4});\n"),
                         "let r = if (c) ({0 .. 3}) else ({1 .. 4});\n")
        formatted = self.formatted("const f = func(c: bool) -> int {\n    return if (c) // why\n        1\n        else 2;\n};\n")
        self.assertIn("return if (c) // why\n", formatted)
        self.assertIn("else 2;", formatted)

    def test_return_unless(self):
        # docs/lang/CoreLanguage.md, Return forms: the guard's '(' is spaced
        # as an `if`'s is, and so is a value after its ')'.
        self.assertEqual(self.formatted("const f=func(x:int)->int{return unless(x>3)1;return unless(x>4)(2);return 0;};\n"),
                         "const f = func(x: int) -> int {\n    return unless (x > 3) 1;\n    return unless (x > 4) (2);\n    return 0;\n};\n")

    def test_using_const(self):
        # docs/lang/CoreLanguage.md, Resources: `using (const name: T = value)`
        # is spaced as a `const` declaration is.
        self.assertEqual(self.formatted("const f=func()->Result<int>{using(const a:Resource=open()){a.flush();}return r;};\n"),
                         "const f = func() -> Result<int> {\n    using (const a: Resource = open()) {\n        a.flush();\n    }\n    return r;\n};\n")

    def test_with_copy(self):
        # docs/lang/Types.md, Records: `with(source) { ... }` is laid
        # out as `new with` is.
        self.assertEqual(self.formatted("let a=with(user){name:\"G\"};\nlet b=with(user){};\n"),
                         "let a = with(user) { name: \"G\" };\nlet b = with(user) {};\n")

    def test_anonymous_record(self):
        # docs/lang/Types.md, Anonymous records: `record (...)` is spaced as
        # a record header is, and `record { ... }` laid out as `with` is.
        self.assertEqual(self.formatted("const f=func(p:record(x:int,y:int))->record(x:int)=>record{x:p.x};\n"
                                        "let a=record{\n  x:1,\n  y:2\n};\n"),
                         "const f = func(p: record (x: int, y: int)) -> record (x: int) => record { x: p.x };\n"
                         "let a = record {\n    x: 1,\n    y: 2,\n};\n")

    def test_loop(self):
        # docs/lang/CoreLanguage.md, Loops: `loop` is spaced as `while` is,
        # and a `while` after its block begins a statement of its own.
        self.assertEqual(self.formatted("const f=func()->void{loop{break;}while(false){}};\n"),
                         "const f = func() -> void {\n    loop {\n        break;\n    }\n    while (false) {}\n};\n")

    def test_byte_literal(self):
        # docs/lang/CoreLanguage.md, Byte literals: a byte literal is one
        # token, spaced as a number is, also where a comment or a line break
        # follows it, in an interpolated string's hole and in a template.
        self.assertEqual(self.formatted("let a=b'}';// c\nlet q=$\"{b'}'}{b'\\''}\";\n"
                                        "let v=[b'{',\n  b'\"'];\nlet t=b'a'.to_string();\nlet n=-(b'A' as int32);\n"),
                         "let a = b'}'; // c\nlet q = $\"{b'}'}{b'\\''}\";\nlet v = [b'{',\n    b'\"'];\n"
                         "let t = b'a'.to_string();\nlet n = -(b'A' as int32);\n")
        source = ("import Std.Ui as ui;\nlet view = html() {\n    <p title={b'}'.to_string()}>{b'\"'.to_string()}</p>\n"
                  "    @if (b'{' == 123 // a comment\n        && true) {\n        <p>{b'}' // a comment\n"
                  "            .to_string()}</p>\n    }\n};\n")
        self.assertEqual(self.formatted(source), source)

    def test_character_literal(self):
        # docs/lang/Types.md, Characters: a character literal is one token,
        # whatever one scalar it holds, kept as written.
        self.assertEqual(self.formatted("let a='é';let b=['\\u{1F600}','😀','}'];\nlet c=$\"{'{'}{'€'}\";\n"),
                         "let a = 'é';\nlet b = ['\\u{1F600}', '😀', '}'];\nlet c = $\"{'{'}{'€'}\";\n")

    def test_tuples_in_parentheses(self):
        # docs/lang/Types.md, Tuples: a one-tuple keeps its trailing comma, a
        # wrapped tuple keeps its layout and its comment, brackets stay an
        # array's, and the result formats to itself.
        source = ("let one:(int32,)=(1,);\nlet pair:(int32,string)=(1,\"a\");\nlet old:int32[]=[1,2];\n"
                  "const f=func(p:(int32,string))->(string,int32){\n  let (a,b)=p;\n  const (c,d)=p;\n"
                  "  return (b,a);\n};\nconst m=func(p:(int32,))->int32=>match(p){(x,)=>x,};\n"
                  "let w=(\n  1, // first\n  2,\n);\nlet g=(1);\n")
        expected = ("let one: (int32,) = (1,);\nlet pair: (int32, string) = (1, \"a\");\n"
                    "let old: int32[] = [1, 2];\n"
                    "const f = func(p: (int32, string)) -> (string, int32) {\n    let (a, b) = p;\n"
                    "    const (c, d) = p;\n    return (b, a);\n};\n"
                    "const m = func(p: (int32,)) -> int32 => match (p) {\n    (x,) => x,\n};\n"
                    "let w = (\n    1, // first\n    2,\n);\nlet g = (1);\n")
        self.assertEqual(self.formatted(source), expected)
        self.assertEqual(self.formatted(expected), expected)

    def test_tuple_in_a_class_head(self):
        # The '(' of a tuple type inside a class head's angle brackets is not
        # the class body's (stdlib/std/collections/map.nra).
        source = ("let It=class<K,V> implements Iterator<(K,V)>(\n"
                  "export let next=func->(K,V)=>(key,value);\n);\n")
        expected = ("let It = class<K, V> implements Iterator<(K, V)> (\n"
                    "    export let next = func -> (K, V) => (key, value);\n);\n")
        self.assertEqual(self.formatted(source), expected)
        self.assertEqual(self.formatted(expected), expected)

    def test_returned_if_expression_layout(self):
        # A returned 'if' expression's 'else' that begins a line at the column
        # of its 'return' stays at the statement's indent, also after a '}'
        # (where the retired 'else -> b;' stood); one written further in is a
        # wrapped line. A parenthesised arm inside parentheses keeps its space.
        source = ("const f = func(c: bool, d: bool) -> int {\n"
                  "    return if (c) match (d) {\n        _ => 1,\n    }\n"
                  "    else if (d) 3\n    else 4;\n};\n"
                  "const g = func(c: bool) -> int {\n    return if (c) 1\n        else 2;\n};\n"
                  "const h = func(c: bool, l: bool) -> bool => if (c) l else (if (c) (!l) else l);\n")
        self.assertEqual(self.formatted(source), source)
        self.assertEqual(self.formatted("const g=func(c:bool)->int{\n  return if(c)1\n  else 2;\n};\n"),
                         "const g = func(c: bool) -> int {\n    return if (c) 1\n    else 2;\n};\n")

    def test_modifiers_split_by_a_comment_stay_in_place(self):
        source = "static // made at startup\nexport let made: int = 0;\n"
        formatted = self.formatted(source)
        self.assertTrue(formatted.startswith("static // made at startup\n"), formatted)
        self.assertIn("export let made: int = 0;", formatted)

    def test_matching_operators_patterns_and_match_is(self):
        # docs/design/Matching030.md, Grammar: `a?.b` and `r?` without
        # spaces, `a ?? b` with spaces, single spaces around a guard, and
        # type patterns in `match (x) {`.
        source = '''const read=func(pet:Pet)->string=>pet  ?.  owner?.name??"x";
const run=func(text:string)->Result<int>{
let x=parse(text) ? ;
let y=if (ready) 1 else 2;
return Result<int>.Ok(x+y);
};
const area=func(shape:Shape)->int=>match(shape){
Shape.Line(n)  if  n>0=>n,
Shape.Box{size:(w,h),label}=>w*h,
_=>0,
};
const kind=func(v:class)->int=>match(v){
shape:Shape if shape.sides>4=>1,
_=>0,
};
'''
        expected = '''const read = func(pet: Pet) -> string => pet?.owner?.name ?? "x";
const run = func(text: string) -> Result<int> {
    let x = parse(text)?;
    let y = if (ready) 1 else 2;
    return Result<int>.Ok(x + y);
};
const area = func(shape: Shape) -> int => match (shape) {
    Shape.Line(n) if n > 0 => n,
    Shape.Box { size: (w, h), label } => w * h,
    _ => 0,
};
const kind = func(v: class) -> int => match (v) {
    shape: Shape if shape.sides > 4 => 1,
    _ => 0,
};
'''
        self.assertEqual(self.formatted(source), expected)
        self.assertEqual(self.formatted(expected), expected)

    def test_defer_using_generators_and_yield(self):
        # docs/design/Lifetime030.md, Tooling: `defer` and one space before
        # its call, joined when split; `using (const name = value) {` with one
        # space before `(`, while a call `using(x)` keeps none; `iterator(`
        # and `iterator<T>(` with none; `yield` and one space.
        source = """const squares=iterator<T>(items:List<T>)->T{
for(let item:T in items){
yield(item);
}
};
const run=func(log:Log)->Result<int>{
defer
log.end();
using(const source=open()){
using(source);
}
return Result<int>.Ok(0);
};
"""
        expected = """const squares = iterator<T>(items: List<T>) -> T {
    for (let item: T in items) {
        yield (item);
    }
};
const run = func(log: Log) -> Result<int> {
    defer log.end();
    using (const source = open()) {
        using(source);
    }
    return Result<int>.Ok(0);
};
"""
        self.assertEqual(self.formatted(source), expected)
        self.assertEqual(self.formatted(expected), expected)

    def test_comments_and_documentation_attachment(self):
        source = '''// ordinary comment: https://example.test/a//b
/// Documentation has @param [in] name and \\return text.
///
/// More **Markdown** and `code`.
const describe=func(name:string)->string{ // trailing function comment
let url="https://example.test/a//b"; /// ordinary inline comment
return name+url; // final comment
};

/// This comment is deliberately detached.

let other=1;
'''
        formatted = self.formatted(source)
        for line in source.splitlines():
            if "//" in line and '"https://' not in line:
                comment = line[line.index("//"):]
                self.assertIn(comment, formatted)
        self.assertIn('; /// ordinary inline comment\n', formatted)
        self.assertIn('/// This comment is deliberately detached.\n\nlet other', formatted)

    def test_class_accessors_tags_and_member_separation(self):
        source = '''const Gauge=class(export let level:int=0;|get:level;|set:{if(value<0){return;}level=value;};export const reset=func(){level=0;};export const read=func()->int=>level;);'''
        formatted = self.formatted(source)
        self.assertIn('const Gauge = class (\n', formatted)
        self.assertIn('    export let level: int = 0;\n        | get: level;\n        | set: {\n', formatted)
        self.assertIn('        };\n\n    export const reset', formatted)
        self.assertIn('    };\n\n    export const read', formatted)

    def test_dot_tags_keep_their_layout(self):
        source = """.Note("declaration")
.[Since("0.3.1")]
const Cell = class (
    export let value = 1;
);
const State = enum (.Likely Ready, .Unlikely Waiting);
const read = func(.Note("parameter") item: Cell) -> int32 {
    .Note("local")
    let result = item
        .value;
    return result;
};
"""
        self.assertEqual(self.formatted(source), source)
        self.assertEqual(execute("--check", source=source.encode()).returncode, 0)

    def test_retired_hash_sigil_is_refused(self):
        # '#' before a tag is E0272, also inside an interpolation in an HTML
        # body, so the formatter leaves the source alone.
        for source in ('#Note("declaration")\nlet value = 1;\n',
                       'let f = html() { <p>{ $"Hello {(func(#Note("input") x: int) -> int => x)(3)}" }</p> };'):
            with self.subTest(source=source):
                result = execute("--stdin", "--stdin-filepath", "format-contract.nra", source=source.encode())
                self.assertNotEqual(result.returncode, 0)
                self.assertIn(b"E0272", result.stderr)

    def test_comments_among_standalone_tags_keep_the_declaration_indent(self):
        source = """let Values = module (
    .[Since("0.3.1"), Stable]
    /// A reading in milliseconds.
    .Unit("ms")
    export let period = 1;
);
"""
        self.assertEqual(self.formatted(source), source)

    def test_generics_shifts_references_and_unary_operators(self):
        source = '''const map=func<T:Renderable>(value:List<List<T>>)->List<T> =>value[0];
const adjust=func(value:int,other:int)->int{return(value<<2)>>1- -other;};
const reference=func(value:&int)->&int=>value;'''
        formatted = self.formatted(source)
        self.assertIn('func<T: Renderable>(value: List<List<T>>) -> List<T>', formatted)
        self.assertIn('(value << 2) >> 1 - -other', formatted)
        self.assertIn('value: &int', formatted)
        self.assertIn('-> &int', formatted)

    def test_expression_operators_of_0_3_0(self):
        # docs/design/Expressions030.md, Tooling: one space around `!==`.
        source = """const f=func(a:int,b:int)->bool=>a!==b||!(a===b);"""
        formatted = self.formatted(source)
        self.assertIn('=> a !== b || !(a === b);', formatted)
        # One space around `..=`, and around the colon of its step.
        formatted = self.formatted("let r=0..=5:2;let t=0..5:2;let u=0..(5);let v=0..=(5);let w=1!==(2);")
        self.assertIn('let r = 0 ..= 5 : 2;', formatted)
        self.assertIn('let t = 0 .. 5 : 2;', formatted)
        self.assertIn('let u = 0 .. (5);', formatted)
        self.assertIn('let v = 0 ..= (5);', formatted)
        self.assertIn('let w = 1 !== (2);', formatted)
        formatted = self.formatted('const s=func(a:string)->string=>a.."b"..("c"..a);')
        self.assertIn('=> a .. "b" .. ("c" .. a);', formatted)
        formatted = self.formatted('const f=func(a:string){let s="";s..=a.."!";s..=(a);};')
        self.assertIn('s ..= a .. "!";', formatted)
        self.assertIn('s ..= (a);', formatted)
        # docs/design/Expressions030.md, Escapes: every escape stays as written.
        formatted = self.formatted('let a="\\u{1F600}\\xC3\\xA9\\0\\\'";let c=\'\\u{e9}\';')
        self.assertIn('let a = "\\u{1F600}\\xC3\\xA9\\0\\\'";', formatted)
        self.assertIn("let c = '\\u{e9}';", formatted)
        # docs/lang/CoreLanguage.md, Return forms: a guarded return keeps its
        # value on the guard's line, a 'match' too; a returned 'if'
        # expression stays on one line.
        formatted = self.formatted('const f=func(x:int)->int{return unless(x>9)1;return unless(x>2)match(x){_=>1,};'
                                   'return if(x>0)1 else  2;};')
        self.assertIn('    return unless (x > 9) 1;', formatted)
        self.assertIn('    return unless (x > 2) match (x) {', formatted)
        self.assertIn('    return if (x > 0) 1 else 2;\n', formatted)

    def test_negation_spacing(self):
        # docs/lang/CoreLanguage.md, Operators: prefix '!' against its
        # operand, and '!is' as one operator.
        source = """let Shape=class();let Circle=class:Shape();
const f=func(a:bool,b:bool,s:Shape)->bool=>!a||!(a&&b)||!!b||!a||s !is   Circle;
const g=func(a:bool)->bool=>![a][0];"""
        formatted = self.formatted(source)
        self.assertIn('=> !a || !(a && b) || !!b || !a || s !is Circle;', formatted)
        self.assertIn('=> ![a][0];', formatted)

    def test_narrowing_colon_spacing(self):
        # docs/design/Expressions030.md, Tooling: `x is y: T`, and an `is` test in an `if` expression.
        source = """let Shape=class();let Circle=class:Shape(export let radius:int=1;);
const f=func(s:Shape,c:bool)->int{if(s is   c2 :Circle&&c2.radius>0){return c2.radius;}if(s !is c3:Circle){return 0;}if(if (c) s is Circle else c){return 1;}return 2;};"""
        formatted = self.formatted(source)
        self.assertIn('    if (s is c2: Circle && c2.radius > 0) {\n', formatted)
        self.assertIn('    if (s !is c3: Circle) {\n', formatted)
        self.assertIn('    if (if (c) s is Circle else c) {\n', formatted)

    def test_character_literals_keep_their_spelling(self):
        # docs/design/Expressions030.md, Tooling: a character literal is
        # written back as written, and a quote in it hides no comment.
        source = r"""let q=b'"';// a comment with " quote
let t=[b'\t',b'\\',b'\'',b'\x41',b'\xff'];let n=b'a'..b'z';let y=t[0]+b'B';let s=$"{b'}'}";"""
        formatted = self.formatted(source)
        self.assertIn("""let q = b'"'; // a comment with " quote""", formatted)
        self.assertIn(r"""let t = [b'\t', b'\\', b'\'', b'\x41', b'\xff'];""", formatted)
        self.assertIn("let n = b'a' .. b'z';", formatted)
        self.assertIn("let y = t[0] + b'B';", formatted)
        self.assertIn("""let s = $"{b'}'}";""", formatted)

    def test_if_initializer_uses_inline_semicolon(self):
        source = 'const run=func{if(let ready=true;ready){return;}else if(let other=false;other){return;}};'
        formatted = self.formatted(source)
        self.assertIn('if (let ready = true; ready) {', formatted)
        self.assertIn('} else if (let other = false; other) {', formatted)

    def test_if_initializer_tags_stay_inline(self):
        source = ('const run=func{if(.Note("m") let p=1;p>0){return;}'
                  'else if(.[Note("n"), Unit("ms")] let q=2;q>0){return;}};')
        formatted = self.formatted(source)
        self.assertIn('    if (.Note("m") let p = 1; p > 0) {\n', formatted)
        self.assertIn('    } else if (.[Note("n"), Unit("ms")] let q = 2; q > 0) {\n', formatted)

    def test_for_header_and_overload_groups(self):
        source = '''let Example=module(export let run=func(){for(let i=0;i<10;i++){if(i==3){continue;}else{let last_=i;last_++;}}}or func(value:int){do{value--;}while(value>0);};);'''
        formatted = self.formatted(source)
        self.assertIn('for (let i = 0; i < 10; i++) {', formatted)
        self.assertIn('} else {', formatted)
        self.assertIn('} or func(value: int) {', formatted)
        self.assertIn('} while (value > 0);', formatted)

    def test_enum_payloads_and_inline_tags(self):
        source = '''const Shape=enum(.Likely Empty,Point{x:int,y:int},Line(int,int));
const make=func->Shape=>Shape.Point{x:1,y:2};'''
        formatted = self.formatted(source)
        self.assertIn('enum (.Likely Empty, Point { x: int, y: int }, Line(int, int))', formatted)
        self.assertIn('Shape.Point { x: 1, y: 2 }', formatted)

    def test_named_match_pattern_does_not_flatten_body(self):
        source = '''const Shape=enum(Point{x:int,y:int},Empty);
const handle=func(value:Shape){match(value){Shape.Point{x,y}=>{if(x>y){return;}},Shape.Empty=>{return;}}};'''
        formatted = self.formatted(source)
        self.assertIn('Shape.Point { x, y } => {\n', formatted)
        self.assertIn('            if (x > y) {\n                return;', formatted)

    def test_braced_pattern_keeps_its_guard_on_the_line(self):
        # docs/lang/Types.md, Match: a braced pattern ends in a '}' that
        # closes the pattern, not a block, so a guard follows it on its line,
        # as it follows a positional pattern.
        source = """const P = record (x: int, y: int);
const g = func(p: P) -> int => match (p) {
    P { x, y } if x > y => x,
    P(x, y) if x > 0 => y,
    _ => 0,
};
"""
        self.assertEqual(self.formatted(source), source)
        self.assertEqual(self.formatted(source.replace("P { x, y } if", "P{x,y}   if")), source)
        anonymous = """const g = func(p: record (x: int, y: int)) -> int => match (p) {
    record { x: 0, y } if y > 1 => y,
    record { x, y } => x,
};
"""
        self.assertEqual(self.formatted(anonymous), anonymous)
        nested = """const P = record (x: int, y: int);
const W = record (p: P, n: int);
const Shape = enum (Box { size: int, p: P }, Dot);
const g = func(w: W, s: (Shape, bool)) -> int {
    const a = match (w) {
        W { p: P { x, y }, n } if x > y => n,
        W(P { x, y }, n) if n > 0 => y,
        W { p: P { x }, n: 0 } => x,
        _ => 0,
    };
    const b = match (s) {
        (Shape.Box { size, p: P { x } }, true) if size > x => size,
        (Shape.Box { size, p: _ }, _) if size > 1 => size,
        _ => 0,
    };
    match (w) {
        W { n } if n > 0 => {
            return n;
        },
        _ => {},
    }
    return a + b;
};
"""
        self.assertEqual(self.formatted(nested), nested)
        # A '}' that ends a block still ends its line.
        self.assertEqual(self.formatted("const f=func(n:int)->void{if(n>0){g();}if(n>1){g();}};\n"),
                         "const f = func(n: int) -> void {\n    if (n > 0) {\n        g();\n    }\n"
                         "    if (n > 1) {\n        g();\n    }\n};\n")

    def test_braced_values_stay_on_their_line(self):
        # docs/lang/Types.md, Records: the '}' of an anonymous record value or
        # of a `with` copy ends a value, so what follows it stays on the line.
        source = """const P = record (x: int, y: int);
const f = func(a: P, n: int) -> int => a.x + n;
const g = func(n: int) -> int {
    const a = record { x: 1 }.x;
    const b = f(with(P(x: 1, y: 2)) { x: 5 }, 2) + 1;
    const c = with(P(x: 1, y: 2)) { x: 3 }.x + 2;
    const d = if (record { a: 1 }.a == 1) 1 else 2;
    const e = record { a: 1, b: 2 } == record { a: 1, b: 2 };
    const h = [record { a: 1 }, record { a: 2 }];
    const i = (if (n > 0) 1 else 2) + 1;
    return a + b + c + d + i;
};
"""
        self.assertEqual(self.formatted(source), source)

    def test_nested_anonymous_record_member_spacing_is_idempotent(self):
        source = 'let Container=class(export let inner:record(\nvalue:int,\nother:string)=record{value:1,other:"o"};export let name:string="nested";);'
        formatted = self.formatted(source)
        self.assertIn('        other: string,\n    ) = record { value: 1, other: "o" };\n\n    export let name:', formatted)
        self.assertEqual(self.formatted(formatted), formatted)

    def test_crlf_bom_and_unicode_comment(self):
        # The source is formatted as the compiler reads it, with CR LF
        # normalized to LF, and written with LF (W08).
        formatted = self.formatted(b'\xef\xbb\xbf/// Unicode: \xf0\x9f\x8c\xb8\r\nlet value=1;\r\n')
        self.assertEqual(formatted, '\ufeff/// Unicode: \U0001f338\nlet value = 1;\n')
        self.assertEqual(self.formatted('let a=1;\rlet b=2;\r'), 'let a = 1;\rlet b = 2;\r')

    def test_crlf_only_differences_are_formatted(self):
        with tempfile.TemporaryDirectory() as directory:
            path = pathlib.Path(directory) / 'source.nra'
            original = b'let count = 1;\r\nlet other = 2;\r\n'
            path.write_bytes(original)
            result = execute('--check', str(path))
            self.assertEqual(result.returncode, 0, result.stderr.decode(errors='replace'))
            self.assertEqual(execute('--check', '--stdin', source=original).returncode, 0)
            result = execute('--write', str(path))
            self.assertEqual(result.returncode, 0, result.stderr.decode(errors='replace'))
            self.assertEqual(path.read_bytes(), original)
            self.assertEqual(execute(str(path)).stdout, b'let count = 1;\nlet other = 2;\n')
            path.write_bytes(b'let count=1;\r\nlet other = 2;\r\n')
            self.assertEqual(execute('--check', str(path)).returncode, 1)
            result = execute('--write', str(path))
            self.assertEqual(result.returncode, 0, result.stderr.decode(errors='replace'))
            self.assertEqual(path.read_bytes(), b'let count = 1;\nlet other = 2;\n')

    def test_tabs_and_custom_width(self):
        source = 'let Example=module(export let value=1;);'
        self.assertIn('\n  export let value', self.formatted(source, '--tab-size', '2'))
        self.assertIn('\n\texport let value', self.formatted(source, '--use-tabs'))

    def test_destructuring_and_array_types(self):
        formatted = self.formatted('let (left,right):(int,int)=(1,2);let values:int[]=[1,2];')
        self.assertIn('let (left, right): (int, int) = (1, 2);', formatted)
        self.assertIn('let values: int[] = [1, 2];', formatted)

    def test_multiple_declarations_and_assignment(self):
        formatted = self.formatted('let a,b:int=1,2;let f=func(){let x:int,y:string=pair();x,y=y,x;'
                                   'xs[i],xs[j]=xs[j],xs[i];last p,q:int;p,_=(1,2);};')
        self.assertIn('let a, b: int = 1, 2;\n', formatted)
        self.assertIn('    let x: int, y: string = pair();\n', formatted)
        self.assertIn('    x, y = y, x;\n', formatted)
        self.assertIn('    xs[i], xs[j] = xs[j], xs[i];\n', formatted)
        self.assertIn('    last p, q: int;\n', formatted)
        self.assertIn('    p, _ = (1, 2);\n', formatted)

    def test_invalid_syntax_refuses_output(self):
        result = execute('--stdin', source=b'let invalid = "unterminated')
        self.assertNotEqual(result.returncode, 0)
        self.assertEqual(result.stdout, b'')

    def test_check_and_explicit_write(self):
        with tempfile.TemporaryDirectory() as directory:
            path = pathlib.Path(directory) / 'source.nra'
            original = b'let count=1;'
            path.write_bytes(original)
            # The file's permissions survive the replacement: its mode, or on
            # Windows its read-only attribute.
            path.chmod(stat.S_IREAD if os.name == 'nt' else 0o640)
            result = execute('--check', str(path))
            self.assertEqual(result.returncode, 1)
            self.assertEqual(path.read_bytes(), original)
            self.assertIn(b'needs formatting', result.stderr)
            result = execute('--write', str(path))
            self.assertEqual(result.returncode, 0, result.stderr.decode())
            self.assertEqual(result.stdout, b'')
            self.assertEqual(path.read_bytes(), b'let count = 1;\n')
            if os.name == 'nt':
                self.assertTrue(path.stat().st_file_attributes & stat.FILE_ATTRIBUTE_READONLY)
                self.assertEqual(sorted(item.name for item in path.parent.iterdir()), ['source.nra'])
                path.chmod(stat.S_IREAD | stat.S_IWRITE)
            else:
                self.assertEqual(path.stat().st_mode & 0o777, 0o640)
            self.assertEqual(execute('--check', str(path)).returncode, 0)

    def test_invalid_batch_does_not_write_valid_files(self):
        with tempfile.TemporaryDirectory() as directory:
            valid = pathlib.Path(directory) / 'valid.nra'
            invalid = pathlib.Path(directory) / 'invalid.nra'
            valid.write_bytes(b'let count=1;')
            invalid.write_bytes(b'let invalid=;')
            result = execute('--write', str(valid), str(invalid))
            self.assertNotEqual(result.returncode, 0)
            self.assertEqual(valid.read_bytes(), b'let count=1;')

    def test_symlink_not_replaced(self):
        with tempfile.TemporaryDirectory() as directory:
            if not can_symlink(directory):
                self.skipTest('this process cannot create symbolic links')
            target = pathlib.Path(directory) / 'target.nra'
            link = pathlib.Path(directory) / 'link.nra'
            target.write_bytes(b'let count=1;')
            link.symlink_to(target)
            result = execute('--write', str(link))
            self.assertNotEqual(result.returncode, 0)
            self.assertTrue(link.is_symlink())
            self.assertEqual(target.read_bytes(), b'let count=1;')

    def test_invalid_options(self):
        for flags in [('--write', '--stdin'), ('--check', '--write'), ('--tab-size', '0'),
                      ('--tab-size', '17'), ('--tab-size', 'two'), ('--tag-style=dot',), ('--unknown',)]:
            with self.subTest(flags=flags):
                result = execute(*flags, source=b'let value=1;')
                self.assertNotEqual(result.returncode, 0)

    def test_grouped_parameters_and_shorthand_keep_the_authors_grouping(self):
        source = """let Point=class(export x: int, export y: int);
const distance=func(a,b:float64,label:string)->string{return label;};
const split=func(a:float64,b:float64,label:string)->string{return label;};
const commented=func(
// the corners
a,   b: float64, // after a group
.Note("text") label : string
)->string{return label;};
"""
        formatted = self.formatted(source)
        self.assertIn("let Point = class (export x: int, export y: int);", formatted)
        self.assertIn("func(a, b: float64, label: string) -> string {", formatted)
        self.assertIn("func(a: float64, b: float64, label: string) -> string {", formatted)
        self.assertIn("// the corners", formatted)
        self.assertIn("// after a group", formatted)
        self.assertIn("a, b: float64,", formatted)

    def test_typeof_and_negation_after_the_rewrite(self):
        # docs/design/Expressions030.md: `typeof(x)` is written against its
        # parenthesis like a call; '!' is written against its operand.
        formatted = self.formatted("let a=typeof (v).name;\nlet b=! (x);\nlet c=! [x];\n")
        self.assertIn("typeof(v).name", formatted)
        self.assertIn("!(x)", formatted)
        self.assertIn("![x]", formatted)

    def test_labels_defaults_interpolation_and_nameof(self):
        # docs/design/Calls030.md, Grammar: a label is written 'name: value',
        # a default 'name: Type = value', and an interpolated string is
        # copied byte for byte. Labels are never added, removed or reordered.
        source = '''const schedule=func(job:string,retries:int=-3,urgent:bool=false,ratio:float64=-0.5)->string=>job;
let first=schedule(urgent : true,job:"backup");
let second=schedule("x",retries:if (ok) 1 else 2);
let text=$"{ job }:{retries:>4}  {{x}} {$"{a}"}";
let name=nameof( schedule );
let lengths=transform(names,func(word)=>word.byte_length);
let r=f(new(0..10:2));
'''
        formatted = self.formatted(source)
        self.assertIn("func(job: string, retries: int = -3, urgent: bool = false, ratio: float64 = -0.5) -> string", formatted)
        self.assertIn('schedule(urgent: true, job: "backup")', formatted)
        self.assertIn('schedule("x", retries: if (ok) 1 else 2)', formatted)
        self.assertIn('$"{ job }:{retries:>4}  {{x}} {$"{a}"}"', formatted)
        self.assertIn("nameof(schedule)", formatted)
        self.assertIn("transform(names, func(word) => word.byte_length)", formatted)
        self.assertIn("new(0 .. 10 : 2)", formatted)

    def test_records(self):
        # docs/design/Records030.md, Formatter: a record is laid out like an
        # enum with named payloads, one component per line with a trailing
        # comma, or on one line when it was written on one line. A call of a
        # function named record keeps its spacing.
        source = '''const P=record(x:int,y:int);
const Q=record (
  // first
  id:int64,
  /// the name
  .Deprecated("no") name:string
);
const total=record(first);
'''
        self.assertEqual(self.formatted(source), '''const P = record (x: int, y: int);
const Q = record (
    // first
    id: int64,
    /// the name
    .Deprecated("no") name: string,
);
const total = record(first);
''')

    def test_record_header_is_judged_apart_from_its_body(self):
        # docs/style/CodingStyle.md: the header keeps its own form, whatever
        # the length of the body and whatever stands before the header.
        body = """(
    export const twice = func() -> int {
        return 2;
    };
);
"""
        for header in ("record (let x: int, let y: int)", "record (x: int, y: int)", "record (let x: int)",
                       "record<T> (let x: T, let y: List<T>)", "class (let x: int, let y: int)",
                       "record (let x: int) implements Shown"):
            source = f"const P = {header} {body}"
            self.assertEqual(self.formatted(source), source)
            comma = source.replace(header, header.replace(")", ",)", 1))
            self.assertEqual(self.formatted(comma), source)
        for header in ("record", "record<T>", "class"):
            source = f"const P = {header} (\n    let x: int,\n    let y: int,\n) {body}"
            self.assertEqual(self.formatted(source), source)
            self.assertEqual(self.formatted(f"const P={header}(let x:int,\nlet y:int) {body}"), source)
            empty = f"const P = {header} (\n    let x: int,\n) ();\n"
            self.assertEqual(self.formatted(empty), empty)
        # The body on the header's line, the declaration over two lines.
        self.assertEqual(self.formatted("const P = record (let x: int) (export const one = func => 1;\n);\n"),
                         "const P = record (let x: int) (\n    export const one = func => 1;\n);\n")
        self.assertEqual(self.formatted("const P =\n  record (let x: int, let y: int);\n"),
                         "const P =\n    record (let x: int, let y: int);\n")
        # An empty header is an error of the program (E0570). The formatter
        # still takes the file, and adds no comma.
        self.assertNotIn(",", self.formatted(f"const P = record () {body}"))

    def test_trailing_comma_of_a_header_stands_before_the_comments(self):
        # docs/lang/Tooling.md: formatting a formatted source changes
        # nothing. The comma goes after the last component, whatever stands
        # between it and the ')'.
        for header, bodies in (("record", ("", " (\n    export const one = func => 1;\n)")), ("record<T>", ("",)),
                               ("class", (" ()",))):
            for body in bodies:
                # A member after a function gets a blank line before it, so the
                # function is a last component only where no body follows.
                function = "let y: func() -> int = func() -> int {\n        return 1;\n    }"
                lasts = ["let y: int", 'let y: string = "a, b // c"', "let y: Map<int, string>"]
                for last in lasts + ([] if "\n" in body else [function]):
                    for rest, expected in (
                            ("\n", "\n"),
                            (" // note\n", " // note\n"),
                            (" // a, b)\n    // more\n", " // a, b)\n    // more\n"),
                            ("\n    // é, own\n", "\n    // é, own\n"),
                            ("\n    /// doc\n", "\n    /// doc\n"),
                            ("\n\n", "\n\n"),
                            ("\n\n    // after a blank line\n\n", "\n\n    // after a blank line\n\n")):
                        start = f"const P = {header} (\n    let x: int, // first\n    {last}"
                        source = f"{start},{expected}){body};\n"
                        with self.subTest(source=source):
                            self.assertEqual(self.formatted(f"{start}{rest}){body};\n"), source)
                            self.assertEqual(self.formatted(source), source)
                            self.assertEqual(self.formatted(f"{start}{rest}){body};\n".replace("\n", "\r\n")), source)

    def test_trailing_comma_of_other_lists_stands_before_the_comments(self):
        # The other lists that get a trailing comma over several lines.
        for start, end in (("const p = with(q) {\n    a: 1,\n    b: 2", "};\n"),
                           ("const p = record {\n    a: 1,\n    b: 2", "};\n"),
                           ("const f = func(p: record (\n    a: int,\n    b: int", ")) => p.a;\n"),
                           ("const t = table<bool, int> (\n    false => 1,\n    true => 2", ");\n"),
                           ("import {\n    first,\n    second", "} from Std.Core.Int32;\n")):
            for rest in ("\n", " // note\n", "\n    // own\n    // more\n", "\n\n"):
                with self.subTest(start=start, rest=rest):
                    self.assertEqual(self.formatted(f"{start}{rest}{end}"), f"{start},{rest}{end}")
                    self.assertEqual(self.formatted(f"{start},{rest}{end}"), f"{start},{rest}{end}")
        # An empty list gets no comma.
        self.assertNotIn(",", self.formatted("const p = with(q) {\n};\n"))

    def test_class_headers(self):
        # docs/lang/Types.md, Class headers: a header is laid out as a
        # record's components are, one component per line with a trailing
        # comma when written over several lines, and on one line, without a
        # trailing comma, when written on one line.
        source = '''let G=class(
x:int,
y:int
);
let C=class(a:int,b:int,);
let D=class(
  /// doc on a
  .SerialName("a")   export a:int, // after a
  // comment before b
  let b:string="x; y"
)(
export let f=func->int=>a;
);
let S=class(a:int,
    b:int);
'''
        self.assertEqual(self.formatted(source), '''let G = class (
    x: int,
    y: int,
);
let C = class (a: int, b: int);
let D = class (
    /// doc on a
    .SerialName("a") export a: int, // after a
    // comment before b
    let b: string = "x; y",
) (
    export let f = func -> int => a;
);
let S = class (
    a: int,
    b: int,
);
''')

    def test_class_header_fix_output_is_formatted(self):
        # The header that `neura check --fix` writes for E0296 is laid out as
        # `neura fmt` lays it out.
        if arguments.standalone:
            return
        source = '''/// Documented class.
export let Documented = class<T> (
    /// The value.
    .SerialName("v") export value: T,
    let count: int,
) (
    export let show = func -> string => $"{count}";
);

let Plain = class (export x: int, export let y: int = 4);
'''
        with tempfile.TemporaryDirectory() as temporary:
            path = pathlib.Path(temporary) / "fix.nra"
            path.write_text(source, encoding="utf-8")
            result = subprocess.run([str(arguments.binary.resolve()), "check", "--fix", str(path)],
                                    capture_output=True, text=True, timeout=60)
            self.assertEqual(result.returncode, 0, result.stderr)
            fixed = path.read_text(encoding="utf-8")
        self.assertIn("export let Documented = class<T> (\n    /// The value.\n", fixed)
        self.assertIn("let Plain = class (export x: int, export let y: int = 4);", fixed)
        self.assertEqual(self.formatted(fixed), fixed)

    def test_copies(self):
        # docs/design/Records030.md, Formatter: a copy written on one line stays
        # on one line; written over several, it has one replacement per line
        # and a trailing comma.
        source = '''let a=with(user){name:"x",id:3};
let b=with(user){};
let c=with(user){
name:"G",
id:3
};
let with=1;
'''
        self.assertEqual(self.formatted(source), '''let a = with(user) { name: "x", id: 3 };
let b = with(user) {};
let c = with(user) {
    name: "G",
    id: 3,
};
let with = 1;
''')

    def test_virtual_accessor_words_are_joined(self):
        # The words of a clause may be separated by any spacing;
        # neura fmt writes them with one space.
        source = '''let Shape=class(
export let label:string="s";
| virtual   get : label;
);
let Named=interface(
let name:string;
| get;
);
'''
        self.assertEqual(self.formatted(source), '''let Shape = class (
    export let label: string = "s";
        | virtual get: label;
);
let Named = interface (
    let name: string;
        | get;
);
''')

    def test_derivations(self):
        # docs/design/Records030.md, Formatter: a derivation's type arguments
        # are written like any generic's, and its mappings one per line.
        source = '''let A=derive json.Codec < User >;
let B=derive json.Codec<Variant<int>>{};
let C=derive json.Codec<Variant<(int,bool)> > {field User.name:"display_name";variant Mode.Fast : "fast";};
let derive=1;
let after=derive<2;
'''
        self.assertEqual(self.formatted(source), '''let A = derive json.Codec<User>;
let B = derive json.Codec<Variant<int>> {};
let C = derive json.Codec<Variant<(int, bool)>> {
    field User.name: "display_name";
    variant Mode.Fast: "fast";
};
let derive = 1;
let after = derive < 2;
''')

    def test_grouping_parentheses_and_brackets_are_spaced_as_operands(self):
        # A '(' or '[' written against an operand opens a call, an index or a
        # parameter list; after an operator or a keyword it groups and is
        # spaced like any operand (docs/style/CodingStyle.md, section 3).
        source = '''const f=func(a:int,b:int)->bool=>a==(b+1)&&(a<<2)>(b)||!(a>b);
const g=func(v:int)->int{return (v>>1)|(v<<(3-v));};
const h=func(x:List<int>,y:int)->int=>x[0]+[1,2][y]-(-y);
let grid=[["a","b"],["c"]];
let t=f<int>(1)(2)[0];
let s=new(0);
'''
        self.assertEqual(self.formatted(source), '''const f = func(a: int, b: int) -> bool => a == (b + 1) && (a << 2) > (b) || !(a > b);
const g = func(v: int) -> int {
    return (v >> 1) | (v << (3 - v));
};
const h = func(x: List<int>, y: int) -> int => x[0] + [1, 2][y] - (-y);
let grid = [["a", "b"], ["c"]];
let t = f<int>(1)(2)[0];
let s = new(0);
''')

    def test_tag_groups_stay_on_one_line(self):
        # A tag group is one line above its declaration (CodingStyle.md,
        # section 6), also after a member that spans several lines, and a
        # group that an earlier formatter split is joined again.
        source = '''let M=module(
.[Immutable,Since("0.3.0")]
export const C=class(export last x:int;);
.[Since("0.3.0"),NoDiscard]
export let f=func(a:int)->int=>a;
.[

NoDiscard, Pure]
export let g=func(a:int)->int=>a;
);
'''
        self.assertEqual(self.formatted(source), '''let M = module (
    .[Immutable, Since("0.3.0")]
    export const C = class (
        export last x: int;
    );

    .[Since("0.3.0"), NoDiscard]
    export let f = func(a: int) -> int => a;
    .[NoDiscard, Pure]
    export let g = func(a: int) -> int => a;
);
''')

    def test_member_separation_comments_and_one_line_members(self):
        # A blank line follows a member that spans several lines and goes
        # before the comments above the next member; one-line members, such
        # as a one-line enum, need none.
        source = '''let M = module (
    const E = enum (A, B);
    const Pair = enum<T> (Both(T, T), Neither);
    // about f
    let f = func -> int => 1;
    let g = func {
        work();
    };
    // about I
    /// Documented.
    let I = interface<T>:Iterable<T> (
        let size = func -> int;
    );
);
'''
        self.assertEqual(self.formatted(source), '''let M = module (
    const E = enum (A, B);
    const Pair = enum<T> (Both(T, T), Neither);
    // about f
    let f = func -> int => 1;
    let g = func {
        work();
    };

    // about I
    /// Documented.
    let I = interface<T>:Iterable<T> (
        let size = func -> int;
    );
);
''')

    def test_statement_layout(self):
        # A do-while's `while` follows its '}', a while statement after a
        # block starts its own line, a ',' in a statement never ends a line,
        # a braced range stays inline, and a member named scope is called as
        # any member is.
        source = '''const run = func(arena: Arena) {
    do { step(); } while (more());
    while (more()) { step(); }
    let left, right: Point = make("a"), new;
    last indices = {0 .. 10};
    last s = arena.scope();
    scope(handle) { step(); }
    match (pick()) { Shape.Line(n) => { step(); }, _ => {}, }
};
'''
        self.assertEqual(self.formatted(source), '''const run = func(arena: Arena) {
    do {
        step();
    } while (more());
    while (more()) {
        step();
    }
    let left, right: Point = make("a"), new;
    last indices = {0 .. 10};
    last s = arena.scope();
    scope (handle) {
        step();
    }
    match (pick()) {
        Shape.Line(n) => {
            step();
        },
        _ => {},
    }
};
''')

    def test_wrapped_lines_are_kept(self):
        # A line break written inside a statement is kept, one level deeper
        # than the line that opened the innermost open parenthesis, bracket
        # or brace, or than the statement's first line. A closing delimiter
        # written on its own line after an opening one that ends its line
        # stays there.
        source = '''const f = func(a: int, b: int) -> string =>
                a.to_string() + b.to_string();
const g = func(first: int,
                         second: int) -> int {
    return combine(
        first,   // the first
        Error.Io {
            kind: Kind.Missing,
            path: "x",
        },
        second
    );
};
let C = class implements Convertible<int16>, Convertible<int64> (
    export let convert = func -> int16 => value as int16
        or func -> int64 => value;
);
const h = func(values: List<int>) -> int {
    return values.length
        + 1;
};
'''
        self.assertEqual(self.formatted(source), '''const f = func(a: int, b: int) -> string =>
    a.to_string() + b.to_string();
const g = func(first: int,
    second: int) -> int {
    return combine(
        first, // the first
        Error.Io {
            kind: Kind.Missing,
            path: "x",
        },
        second
    );
};
let C = class implements Convertible<int16>, Convertible<int64> (
    export let convert = func -> int16 => value as int16
        or func -> int64 => value;
);
const h = func(values: List<int>) -> int {
    return values.length
        + 1;
};
''')

    def test_accessor_block_indentation(self):
        source = '''let Gauge = class (
    export let level: int = 0;
        | get: level;
        | set: {
            if (value < 0) {
                trap_with_message("negative");
            }
            level = value;
        };
);
'''
    def test_islands_shift_indentation_only(self):
        source = """import Std.Ui as ui;

let part_row = html(name: string, count: int32) {
        <li class="part" title="two
   lines">
          <span>{name}</span>   
            <pre>  keep
      this   
  </pre>
          <!-- a
     comment -->
            @if (count > 0) {
                <strong>{ "a}b" /* x
  y */ }</strong>
            }
        </li>
};

let Inner = module (
  const Styles = css {
  .a { color: red; }   
      .b { content: "x"; }  /* keep
         this */
};
);
"""
        expected = """import Std.Ui as ui;

let part_row = html(name: string, count: int32) {
    <li class="part" title="two
   lines">
      <span>{name}</span>
        <pre>  keep
      this   
  </pre>
      <!-- a
     comment -->
        @if (count > 0) {
            <strong>{ "a}b" /* x
  y */ }</strong>
        }
    </li>
};

let Inner = module (
    const Styles = css {
        .a { color: red; }
            .b { content: "x"; }  /* keep
         this */
    };
);
"""
        formatted = self.formatted(source)
        self.assertEqual(formatted, expected)
        if arguments.standalone:
            return
        # Re-indenting never changes a template's descriptor.
        with tempfile.TemporaryDirectory() as temporary:
            descriptors = []
            for name, text in (("before.nra", source), ("after.nra", formatted)):
                path = pathlib.Path(temporary) / name
                path.write_bytes(text.encode("utf-8"))
                result = subprocess.run([str(arguments.binary.resolve()), "emit-ir", "--no-optimize", str(path)],
                                        capture_output=True, text=True, timeout=60)
                self.assertEqual(result.returncode, 0, result.stderr)
                descriptors.append([line.strip().split(" : string at ")[0] for line in result.stdout.splitlines()
                                    if '{\\"encoding\\":1' in line])
            self.assertTrue(descriptors[0])
            self.assertEqual(descriptors[0], descriptors[1])

    def test_one_line_islands_are_kept(self):
        source = 'let ready = html() { <p>Ready</p> };\nconst Empty = css { };\n'
        self.assertEqual(self.formatted(source), source)

    def test_real_language_corpus(self):
        repository = pathlib.Path(__file__).resolve().parents[2]
        sources = sorted((repository / 'examples').rglob('*.nra'))
        sources += sorted((repository / 'stdlib').rglob('*.nra'))
        self.assertGreater(len(sources), 100)
        for source in sources:
            with self.subTest(source=str(source.relative_to(repository))):
                # The standard library and the examples are formatted:
                # `neura fmt --check` passes on both trees.
                self.assertEqual(self.formatted(source.read_bytes()), source.read_text(encoding='utf-8'))


if __name__ == '__main__':
    unittest.main(argv=[sys.argv[0]] + unittest_arguments)
