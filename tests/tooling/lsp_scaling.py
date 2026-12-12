#!/usr/bin/env python3
"""Real editor scaling and immutable coordinate-index regressions.

The growth checks count the server's work instead of timing it: with
NEURA_TEST_WORK_COUNTS set, the server answers the test-only request
`neura/test/workCounts` with exact counts (src/util/work_counts.hpp). A count
taken at three sizes, n, 2n and 4n, may grow from 2n to 4n by at most twice
its growth from n to 2n, plus a small allowance: linear work passes, and
quadratic work fails, whatever the load on the machine. A count that is
meant to grow as n log n states the larger factor it allows, and why. The
first test's broad time limits
remain as a guard against a request that stops answering.
"""
import concurrent.futures
import os
import pathlib
import re
import shutil
import subprocess
import tempfile
import time
import unittest

from lsp_protocol import BINARY, REPOSITORY, Client, params


# The allowance of a growth check: a constant amount of work, such as a
# request's fixed setup, and 1% of the growth for rounding.
ALLOWANCE_UNITS = 16
ALLOWANCE = 0.01


def counts(client):
    """The server's work counts so far, by name."""
    return client.request('neura/test/workCounts', {})


def counted(client, request, keys):
    """The work `request` does, for each of `keys`."""
    before = counts(client)
    missing = [key for key in keys if key not in before]
    if missing:
        raise AssertionError(f'the server reports no count named {missing}')
    result = request()
    after = counts(client)
    return result, {key: after[key] - before[key] for key in keys}


class Scaling(unittest.TestCase):
    def setUp(self):
        self.directory = tempfile.TemporaryDirectory(prefix='neura-lsp-scaling-')
        self.root = pathlib.Path(self.directory.name).resolve()
        # Every server this test starts counts its work and writes the
        # counts here when it exits.
        os.environ['NEURA_TEST_WORK_COUNTS'] = str(self.root / 'work-counts.txt')
        self.client = Client(self.root)

    def tearDown(self):
        self.client.close()
        os.environ.pop('NEURA_TEST_WORK_COUNTS', None)
        self.directory.cleanup()

    def assert_linear(self, name, sizes, measured, factors=None):
        """Each count grows from the middle size to the largest by at most
        twice its growth from the smallest to the middle (or the factor
        `factors` gives the count), plus the allowance, and some count is
        not zero."""
        self.assertTrue(any(value for count in measured for value in count.values()),
                        f'{name}: the server counted no work')
        for key in measured[0]:
            first, middle, last = (count[key] for count in measured)
            growth, then = middle - first, last - middle
            factor = (factors or {}).get(key, 2)
            bound = int(factor * growth) + max(ALLOWANCE_UNITS, int(ALLOWANCE * growth))
            print(f'{name}: {key} {first} / {middle} / {last} at {sizes[0]} / {sizes[1]} / {sizes[2]}, '
                  f'growth {growth} then {then} (at most {bound})')
            self.assertLessEqual(then, bound, f'{name}: {key} {first} / {middle} / {last} at {sizes}')

    def test_large_symbol_reference_and_completion_requests(self):
        path = self.root / 'large.nra'
        pieces = ['let Library = module (']
        for index in range(1000):
            pieces.append(f'''    export let function_{index} = func(value: int32) -> int32 {{
        let a = value;
        let b = a;
        let c = b;
        let d = c;
        let e = d;
        let f = e;
        return f;
    }};
''')
        pieces.append(');')
        source = '\n'.join(pieces) + '\n'
        self.assertGreaterEqual(len(source.splitlines()), 10000)
        path.write_text(source)
        started = time.monotonic()
        self.client.open(path, source)
        symbols = self.client.request('textDocument/documentSymbol', params(path))
        cold = time.monotonic() - started
        self.assertLess(cold, 15, 'large-file analysis and coordinates must avoid full-prefix walks')
        self.assertEqual(len(symbols[0]['children']), 1000)
        self.assertEqual(symbols[0]['children'][-1]['name'], 'function_999')
        declaration = self.client.request('textDocument/definition', params(path, 9998, 15))
        self.assertEqual(declaration['range']['start'], {'line': 9997, 'character': 12})
        started = time.monotonic()
        for _ in range(10):
            completion = self.client.request('textDocument/completion', params(path, 2, 15))
            self.assertTrue(completion['items'])
        self.assertLess(time.monotonic() - started, 5, 'warm completion must reuse the immutable analysis')
        changed = source.replace('let a = value', 'let a = value + 1', 1)
        started = time.monotonic()
        self.client.notify('textDocument/didChange', {'textDocument': {'uri': path.as_uri(), 'version': 2},
                            'contentChanges': [{'text': changed}]})
        self.assertEqual(len(self.client.request('textDocument/documentSymbol', params(path))[0]['children']), 1000)
        self.assertLess(time.monotonic() - started, 15, 'an edit must rebuild bounded indexes once')

    def test_completion_words_and_alias_renames_grow_linearly(self):
        # Completion reads the place of a word from the tokens before it, and
        # a rename of an import alias checks every name of the file before
        # and after: completion reads each token a bounded number of times,
        # and the rename finds each name's place among its edits by a
        # binary search, so neither grows quadratically with the file.
        (self.root / 'words.nra').write_text('let Words = module (\n'
                                             '    export let hello = func() -> int => 1;\n);\n')

        def nested(n):
            # n blocks inside one another, after 20n statements, with the
            # word written in the innermost loop.
            return ('const f = func() {\n' + '    let v = 1;\n' * (20 * n) + '    while (true) {\n' * n +
                    '        \n' + '    }\n' * n + '};\n')

        def aliased(n):
            # Names of one width, so that the file's length is linear in n.
            return ('import { hello as greet } from Words;\nconst f = func() -> int {\n' +
                    ''.join(f'    let v{i:05} = greet();\n' for i in range(n)) + '    return 0;\n};\n')

        def completion(n):
            path = self.root / f'nested{n}.nra'
            source = nested(n)
            self.client.open(path, source)
            self.client.request('textDocument/documentSymbol', params(path))
            line = source.count('\n', 0, source.index('        \n'))
            items, work = counted(self.client, lambda: self.client.request(
                'textDocument/completion', params(path, line, 8))['items'], ['completion-tokens-read'])
            self.assertIn('break', {item['label'] for item in items if item['kind'] == 14})
            return work

        def rename(n):
            path = self.root / f'aliased{n}.nra'
            self.client.open(path, aliased(n))
            self.client.request('textDocument/documentSymbol', params(path))
            result, work = counted(self.client, lambda: self.client.request(
                'textDocument/rename', {**params(path, 0, 18), 'newName': 'salute'}),
                ['rename-mapping-steps', 'analyses-run', 'documents-parsed', 'lowered-expressions'])
            self.assertEqual(sum(len(change['edits']) for change in result['documentChanges']), n + 1)
            return work

        # A rename maps each of its n places by a binary search of its n
        # edits: n log n steps. For f(n) = n log2 n, f(4n) - f(2n) is
        # 2 (L + 3) / (L + 2) times f(2n) - f(n), with L = log2 n: about
        # 2.2 at n = 500, so 2.5 bounds it, and a walk of the edits before
        # each place, whose growth is 4 times, still fails.
        factors = {'rename-mapping-steps': 2.5}
        for name, measure, n in (('completion', completion, 300), ('rename', rename, 500)):
            with self.subTest(request=name):
                sizes = (n, 2 * n, 4 * n)
                self.assert_linear(name, sizes, [measure(size) for size in sizes], factors)

    def test_rename_grows_linearly_with_the_workspace(self):
        # A rename checks the files that can name the renamed declaration:
        # for a local, its own file. Each analysis reads the workspace once,
        # so the rename's work grows linearly with the number of files that
        # spell the name.
        def rename(n):
            workspace = self.root / f'files{n}'
            workspace.mkdir()
            for i in range(n):
                (workspace / f'f{i}.nra').write_text(
                    f'let M{i} = module (\n    export let value{i} = func(v: int) -> int {{\n'
                    f'        let total = v + 1;\n        return total;\n    }};\n);\n')
            client = Client(workspace)
            try:
                path = workspace / 'f0.nra'
                client.open(path, path.read_text())
                client.request('textDocument/documentSymbol', params(path))
                result, work = counted(client, lambda: client.request(
                    'textDocument/rename', {**params(path, 2, 12), 'newName': 'sum'}),
                    ['analyses-run', 'documents-parsed', 'lowered-expressions', 'rename-mapping-steps'])
                self.assertEqual(sum(len(change['edits']) for change in result['documentChanges']), 2)
                return work
            finally:
                client.close()

        sizes = (50, 100, 200)
        measured = [rename(n) for n in sizes]
        self.assert_linear('workspace rename', sizes, measured)
        # Only the local's own file is analyzed, however many files spell
        # its name: an analysis of each of them would grow linearly too, but
        # each analysis indexes the whole workspace again.
        for key in ('analyses-run', 'lowered-expressions'):
            self.assertEqual(len({count[key] for count in measured}), 1,
                             f'workspace rename: {key} {[count[key] for count in measured]} at {sizes}')

    def test_a_library_request_reads_the_library_files_that_spell_the_name(self):
        # The references of a library export read the syntax of the library
        # files that spell its name and analyze none of them, so twenty more
        # such files, each importing a large part of the library, add the
        # reading of those twenty files and no analysis.
        library = self.root / 'stdlib'
        shutil.copytree(REPOSITORY / 'stdlib', library)
        workspace = self.root / 'user'
        workspace.mkdir()
        path = workspace / 'm.nra'
        source = ('import { Duration as D, of_seconds } from Std.Time.Duration;\n'
                  'const f = func(d: D) -> D => of_seconds(1);\n')
        path.write_text(source)

        def first_request():
            client = Client(workspace, stdlib=library)
            try:
                client.open(path, source)
                client.request('textDocument/hover', params(path, 1, 30))
                found, work = counted(client, lambda: client.request(
                    'textDocument/references', {**params(path, 0, source.index('of_seconds')),
                                                'context': {'includeDeclaration': True}}),
                    ['analyses-run', 'lowered-expressions', 'documents-parsed'])
                return work, {pathlib.Path(item['uri']).name for item in found}
            finally:
                client.close()

        small, files = first_request()
        self.assertLessEqual({'m.nra', 'duration.nra', 'pool.nra', 'fetch.nra'}, files)
        extra = library / 'std' / 'extra'
        extra.mkdir()
        for index in range(20):
            (extra / f'waits{index}.nra').write_text(
                'import Std.Net.Tls.Acme as acme;\nimport Std.Time.Duration as durations;\n'
                f'export let Waits{index} = module (\n'
                f'    export let wait = func() -> durations.Duration => durations.of_seconds({index});\n);\n')
        large, files = first_request()
        self.assertLessEqual({f'waits{index}.nra' for index in range(20)}, files)
        print(f'library references: {small} without, {large} with 20 more files')
        self.assertEqual((large['analyses-run'], large['lowered-expressions']),
                         (small['analyses-run'], small['lowered-expressions']),
                         f'the 20 files were analyzed: {small}, then {large}')
        self.assertLessEqual(large['documents-parsed'] - small['documents-parsed'], 20,
                             f'more than the 20 files were read: {small}, then {large}')

    STATEMENT = {
        'let': 'let z = 1;', 'const': 'const z = 1;', 'last': 'last z = 1;', 'if': 'if (true) { }',
        'while': 'while (true) { }', 'loop': 'loop { break; }', 'do': 'do { } while (false);',
        'for': 'for (let j = 0; j < 1; j++) { }', 'return': 'return 1;', 'match': 'match (c) { _ => { } }',
        'scope': 'scope { }', 'spawn': 'spawn work();', 'select': 'select { }', 'defer': 'defer work();',
        'using': 'using (const r = make()) { }', 'yield': 'yield 1;', 'new': 'new C<int>();',
        'with': 'with (new C<int>()) { size: 2 };', 'typeof': 'typeof(1);', 'nameof': 'nameof(c);',
        'export': 'export let z = 1;', 'static': 'static let z = 1;', 'override': 'override let z = 1;',
        'sealed': 'sealed let Z = class ( );', 'synchronized': 'synchronized let Z = class ( );',
        'extension': 'extension let z = func(x: int) -> int => x;', 'proof': 'proof let L: {==};',
        'import': 'import Std.Io.Console;', 'break': 'break;', 'continue': 'continue;', 'else': 'else { }',
    }
    VALUE = {
        'if': 'if (true) 1 else 2', 'match': 'match (c) { _ => 1 }', 'new': 'new C<int>()',
        'with': 'with (new C<int>()) { size: 2 }', 'typeof': 'typeof(1)', 'nameof': 'nameof(c)', 'nil': 'nil',
        'true': 'true', 'false': 'false', 'func': 'func() -> int => 1', 'iterator': 'iterator() -> int { yield 1; }',
        'spawn': 'spawn make()', 'class': 'class ( )', 'interface': 'interface ( )', 'module': 'module ( )',
        'enum': 'enum (A)', 'record': 'record (x: int)', 'singleton': 'singleton ( )', 'derive': 'derive j.Codec<P>',
        'law': 'law (claim: { true == true : bool };)', 'unless': 'unless (false) 1', 'else': 'else 2',
    }

    def test_completion_at_every_cut_of_a_program(self):
        # A buffer cut off after any token: completion at its end answers,
        # with no word that cannot follow, and the server keeps serving.
        source = ('import { hello as greet } from Words;\n'
                  'let C = class<T> (\n    export let size: int = 0;\n    export static const make = func() -> int => 1;\n);\n'
                  'const g = iterator(n: int) -> int {\n    for (let i = 0; i < n; i++) {\n        yield i;\n    }\n};\n'
                  'const f = func(c: int) -> int {\n    let p = if (c > 0) 1 else 2;\n    loop {\n'
                  '        match (c) {\n            1 => { break; },\n            _ => { continue; },\n        }\n    }\n'
                  '    return unless (c > 0) with (new C<int>()) { size: 2 }.size;\n};\n')
        offered = {}
        cuts = sorted({index for index, character in enumerate(source)
                       if character in ' \n;(){}<>,.=' or (index and source[index - 1] in '(){}<>,.;=')})
        for index, cut in enumerate(cuts):
            path = self.root / f'cut{index}.nra'
            text = source[:cut]
            self.client.open(path, text)
            line = text.count('\n')
            column = len(text) - (text.rfind('\n') + 1)
            items = self.client.request('textDocument/completion', params(path, line, column))['items']
            words = {item['label'] for item in items if item['kind'] == 14}
            self.assertFalse(words & {'not', 'promote', 'mut', 'invariant'}, (cut, words))
            for word in words:
                offered.setdefault(word, []).append(cut)
        self.assertTrue(self.client.request('textDocument/completion', params(path, 0, 0))['items'])
        # Each word, at the first, a middle and the last cut it is offered
        # at, parses there: written as a statement or as a value, before the
        # rest of the program, before an operator joining it to the value
        # that follows, or in place of the rest of the statement, one of
        # them has no syntax error.
        samples = sorted({(word, cuts[i]) for word, cuts in offered.items()
                          for i in {0, len(cuts) // 2, len(cuts) - 1}})

        def syntax_errors(text, name):
            written = self.root / name
            written.write_text(text)
            # These checks count nothing that this test reads.
            environment = {key: value for key, value in os.environ.items() if key != 'NEURA_TEST_WORK_COUNTS'}
            stderr = subprocess.run([BINARY, 'check', str(written)], capture_output=True, text=True,
                                    env=environment).stderr
            return set(re.findall(r'error\[(E02\d\d)\]', stderr)), stderr

        # The program's own syntax errors (a literal pattern) stay.
        baseline, _ = syntax_errors(source, 'baseline.nra')

        def statement_end(at):
            # The `;` that ends the statement at `at`, or the closer of what
            # holds it.
            depth = 0
            for index in range(at, len(source)):
                if source[index] in '([{':
                    depth += 1
                elif source[index] in ')]}':
                    if depth == 0:
                        return index
                    depth -= 1
                elif source[index] == ';' and depth == 0:
                    return index
            return -1

        def parses(sample):
            word, cut = sample
            # The word replaces the part of it already typed.
            while cut and (source[cut - 1].isalnum() or source[cut - 1] == '_'):
                cut -= 1
            end = statement_end(cut)
            candidates = []
            if word in self.STATEMENT:
                candidates += [self.STATEMENT[word] + source[cut:]]
                if end >= 0: candidates.append(self.STATEMENT[word] + source[end + (source[end] == ';'):])
            if word in self.VALUE:
                candidates += [self.VALUE[word] + source[cut:], self.VALUE[word] + ' + ' + source[cut:]]
                if end >= 0: candidates.append(self.VALUE[word] + source[end:])
            stderr = ''
            for index, rest in enumerate(candidates):
                codes, stderr = syntax_errors(source[:cut] + rest, f'parse_{word}_{cut}_{index}.nra')
                if codes <= baseline:
                    return None
            return stderr

        with concurrent.futures.ThreadPoolExecutor(max(4, os.cpu_count() or 1)) as pool:
            for (word, cut), stderr in zip(samples, pool.map(parses, samples)):
                with self.subTest(word=word, cut=cut):
                    self.assertIsNone(stderr, f'{word} at {source[:cut][-40:]!r}:\n{stderr}')

    def test_coordinate_index_changes_with_same_length_text(self):
        path = self.root / 'coordinates.nra'
        source = 'let before = "😀";\r\nlet target = 1;\r\n'
        self.client.open(path, source)
        symbols = self.client.request('textDocument/documentSymbol', params(path))
        self.assertEqual(symbols[1]['selectionRange']['start'], {'line': 1, 'character': 4})
        changed = source.replace('\r\n', '  ', 1)
        self.assertEqual(len(changed.encode()), len(source.encode()))
        self.client.notify('textDocument/didChange', {'textDocument': {'uri': path.as_uri(), 'version': 2},
                            'contentChanges': [{'text': changed}]})
        symbols = self.client.request('textDocument/documentSymbol', params(path))
        prefix = changed[:changed.index('target')]
        self.assertEqual(symbols[1]['selectionRange']['start'],
                         {'line': 0, 'character': len(prefix.encode('utf-16-le')) // 2})


if __name__ == '__main__': unittest.main()
