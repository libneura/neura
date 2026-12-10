#!/usr/bin/env python3
"""The one-word optional across the NeuraIR boundary (docs/lang/Types.md,
Generic enums; docs/Project.md, NeuraIR).

A `.nir` module keeps every `T?` as the library's enum; the one-word form of
an optional class reference is chosen at specialization. So a program that
imports the module from `.nir` builds the same image as the program built
from the module's source, for `C?`, `C??`, a value optional and a generic
function over `T?`, and the image runs the same. The specialized listing has
no enum operation left on an optional class reference, while the nested one
keeps its enum.

Usage: optional-layout.py <neura>
"""
import pathlib
import re
import subprocess
import sys
import tempfile
import unittest

NEURA = pathlib.Path(sys.argv[1]).resolve()

LIBRARY = '''
import * from Std.Core.Optional;

export let Shelf = module (
    export let Box = class (
        export last name: string;
        export let link: Box? = nil;
        export let init = func(name: string) => set;
        export let linked = func -> Box? => link;
        export override let to_string = func -> string => "box " + name;
    );
    export let find = func(name: string) -> Box? {
        if (name == "") { return Optional<Box>.None; }
        return Optional<Box>.Some(new Box(name));
    };
    export let nested = func(state: int) -> Box?? {
        if (state == 0) { return Optional<Box?>.None; }
        if (state == 1) { return Optional<Box?>.Some(Optional<Box>.None); }
        return Optional<Box?>.Some(Optional<Box>.Some(new Box("deep")));
    };
    export let count = func(n: int) -> int? {
        if (n < 0) { return Optional<int>.None; }
        return Optional<int>.Some(n);
    };
    export let either = func<T>(value: T?, fallback: T) -> T => match (value) {
        Optional.None => fallback,
        Optional.Some(present) => present,
    };
    export let text = func<T>(value: T) -> string => value.to_string();
);
'''

APP = '''
import Std.Io.Console as console;
import Std.Program as program;
import {source} as shelf;

export let Main = module : program.Entry (
    export override let main = func(args: string[]) -> program.ExitCode {{
        console.print_line(shelf.text(shelf.find("a")) + " " + shelf.text(shelf.find("")));
        console.print_line(shelf.text(shelf.nested(0)) + " " + shelf.text(shelf.nested(1)) + " "
                           + shelf.text(shelf.nested(2)));
        console.print_line(shelf.text(shelf.count(3)) + " " + shelf.text(shelf.count(-1)));
        let fallback = new shelf.Box("fallback");
        console.print_line(shelf.either<shelf.Box>(shelf.find(""), fallback).name + " "
                           + shelf.either<shelf.Box>(shelf.find("b"), fallback).name + " "
                           + shelf.either<int>(shelf.count(-1), 9).to_string());
        console.print_line(typeof(shelf.find("a")).name + " " + typeof(shelf.nested(1)).name);
        return program.ExitCode.Ok;
    }};
);
'''

EXPECTED = 'box a nil\nnil Some(nil) box deep\n3 nil\nfallback b 9\nBox? Box??\n'


def run(*arguments, cwd=None):
    return subprocess.run([str(NEURA), *arguments], capture_output=True, text=True, timeout=300, cwd=cwd,
                          env={'NEURA_GPU': 'off', 'PATH': '/usr/bin:/bin'})


class OptionalLayoutTests(unittest.TestCase):
    def test_source_and_nir_build_the_same_image(self):
        with tempfile.TemporaryDirectory() as scratch:
            directory = pathlib.Path(scratch)
            (directory / 'shelf.nra').write_text(LIBRARY)
            result = run('emit-ir', 'shelf.nra', '-o', 'shelf.nir', cwd=directory)
            self.assertEqual(result.returncode, 0, result.stderr)
            images = []
            for source, files in (('"shelf.nir".Shelf', []), ('Shelf', ['shelf.nra'])):
                (directory / 'app.nra').write_text(APP.format(source=source))
                result = run('build', '--no-source-map', 'app.nra', *files, '-o', 'app.nvr', cwd=directory)
                self.assertEqual(result.returncode, 0, result.stderr)
                for tier in ([], ['--tier=0']):
                    result = run('run', *tier, 'app.nvr', cwd=directory)
                    self.assertEqual(result.returncode, 0, result.stderr)
                    self.assertEqual(result.stdout, EXPECTED, (source, tier))
                images.append((directory / 'app.nvr').read_bytes())
            self.assertEqual(images[0], images[1])

    def test_an_optional_class_reference_is_one_word_after_specialization(self):
        with tempfile.TemporaryDirectory() as scratch:
            directory = pathlib.Path(scratch)
            (directory / 'shelf.nra').write_text(LIBRARY)
            (directory / 'app.nra').write_text(APP.format(source='Shelf'))
            lowered = run('emit-ir', '--no-optimize', 'app.nra', 'shelf.nra', cwd=directory)
            self.assertEqual(lowered.returncode, 0, lowered.stderr)
            self.assertRegex(lowered.stdout, r'function "find" : Optional#\d+<Box#\d+>')
            specialized = run('emit-ir', 'app.nra', 'shelf.nra', cwd=directory)
            self.assertEqual(specialized.returncode, 0, specialized.stderr)
            # No declaration or operation has the erased instance's type, which
            # stays only on the unused enum and its variants; C?? keeps its enum, now
            # over the one-word C?.
            uses = [line for line in specialized.stdout.splitlines()
                    if re.search(r': Optional<Box>#\d+', line)
                    and not re.search(r'(enum "Optional<Box>"|variant "(None|Some)")', line)]
            self.assertEqual(uses, [])
            # The listing marks what was a C? with the `?` it was written with:
            # the declaration, and a read of it.
            self.assertRegex(specialized.stdout, r'function "find" : Box#\d+\? ')
            self.assertRegex(specialized.stdout, r'function "nested" : Optional<Optional<Box>>#\d+ ')
            self.assertRegex(specialized.stdout, r'class "Box" : Box#\d+ ')
            self.assertRegex(specialized.stdout, r'\n *nil : Box#\d+\? at ')
            self.assertRegex(specialized.stdout, r'\n *field %\d+ : Box#\d+\? at ')

if __name__ == '__main__':
    sys.argv = sys.argv[:1]
    unittest.main()
