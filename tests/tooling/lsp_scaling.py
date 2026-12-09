#!/usr/bin/env python3
"""Real editor scaling and immutable coordinate-index regressions.

The broad limits detect accidental quadratic prefix/token walks while allowing
Debug builds and shared CI runners; release benchmarks use tighter budgets.
"""
import pathlib
import tempfile
import time
import unittest

from lsp_protocol import Client, params


class Scaling(unittest.TestCase):
    def setUp(self):
        self.directory = tempfile.TemporaryDirectory(prefix='neura-lsp-scaling-')
        self.root = pathlib.Path(self.directory.name).resolve()
        self.client = Client(self.root)

    def tearDown(self):
        self.client.close()
        self.directory.cleanup()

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

    def timed(self, request):
        """The least of three runs of a request: the noise of a shared machine
        only adds time."""
        times = []
        for _ in range(3):
            started = time.monotonic()
            request()
            times.append(time.monotonic() - started)
        return min(times)

    def test_completion_words_and_alias_renames_grow_linearly(self):
        # Completion reads the place of a word from the tokens before it, and
        # a rename of an import alias checks every name of the file before
        # and after: at four times the size each takes about four times as
        # long, not sixteen.
        (self.root / 'words.nra').write_text('let Words = module (\n'
                                             '    export let hello = func() -> int => 1;\n);\n')

        def nested(n):
            # n blocks inside one another, after 20n statements, with the
            # word written in the innermost loop.
            return ('let f = func() {\n' + '    let v = 1;\n' * (20 * n) + '    while (true) {\n' * n +
                    '        \n' + '    }\n' * n + '};\n')

        def aliased(n):
            return ('import { hello as greet } from Words;\nlet f = func() -> int {\n' +
                    ''.join(f'    let v{i} = greet();\n' for i in range(n)) + '    return 0;\n};\n')

        def completion(n):
            path = self.root / f'nested{n}.nra'
            source = nested(n)
            self.client.open(path, source)
            line = source.count('\n', 0, source.index('        \n'))
            words = lambda: {item['label'] for item in self.client.request(
                'textDocument/completion', params(path, line, 8))['items'] if item['kind'] == 14}
            self.assertIn('break', words())
            return self.timed(words)

        def rename(n):
            path = self.root / f'aliased{n}.nra'
            self.client.open(path, aliased(n))
            edits = lambda: self.client.request('textDocument/rename', {**params(path, 0, 18), 'newName': 'salute'})
            self.assertEqual(sum(len(change['edits']) for change in edits()['documentChanges']), n + 1)
            return self.timed(edits)

        for name, measure, n in (('completion', completion, 300), ('rename', rename, 500)):
            with self.subTest(request=name):
                small, large = measure(n), measure(4 * n)
                self.assertLess(large / max(small, 1e-3), 8, f'{name}: {small:.3f}s at {n}, {large:.3f}s at {4 * n}')

    def test_completion_at_every_cut_of_a_program(self):
        # A buffer cut off after any token: completion at its end answers,
        # with no word that cannot follow, and the server keeps serving.
        source = ('import { hello as greet } from Words;\n'
                  'let C = class<T> (\n    export let size: int = 0;\n    export static let make = func() -> int => 1;\n);\n'
                  'let g = iterator(n: int) -> int {\n    for (let i = 0; i < n; i++) {\n        yield i;\n    }\n};\n'
                  'let f = func(c: int) -> int {\n    let p = if (c > 0) 1 else 2;\n    loop {\n'
                  '        match (c) {\n            1 => { break; },\n            _ => { continue; },\n        }\n    }\n'
                  '    return unless (c > 0) with (new C<int>()) { size: 2 }.size;\n};\n')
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
            self.assertFalse(words & {'not', 'promote', 'mut'}, (cut, words))
        self.assertTrue(self.client.request('textDocument/completion', params(path, 0, 0))['items'])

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
