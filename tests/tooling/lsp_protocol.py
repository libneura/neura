#!/usr/bin/env python3
"""Real compiler/LSP contract checks, including unsaved cross-file source."""
import concurrent.futures
import json
import os
import pathlib
import queue
import re
import shutil
import subprocess
import sys
import tempfile
import threading
import unittest

# How long a reply may take. CTest gives the scale of its own time limits, which a
# slow configuration such as a sanitized build raises.
REPLY_SECONDS = 30 * int(os.environ.get('NEURA_TEST_TIMEOUT_SCALE', '1'))

BINARY = pathlib.Path(sys.argv.pop(1)).resolve()
REPOSITORY = pathlib.Path(__file__).resolve().parents[2]


class Client:
    # `stdlib` is the standard library the client names: the repository's,
    # another directory, or None to name none.
    def __init__(self, root, stdlib=REPOSITORY / 'stdlib'):
        self.process = subprocess.Popen([str(BINARY), 'lsp', '--stdio'], stdin=subprocess.PIPE,
                                        stdout=subprocess.PIPE, stderr=subprocess.PIPE, cwd=root)
        self.messages = queue.Queue()
        self.sequence = 0
        self.notifications = []
        self.reader = threading.Thread(target=self.read, daemon=True)
        self.reader.start()
        options = {'sourceRoots': [str(root)], 'trusted': True}
        if stdlib is not None:
            options['stdlibPath'] = str(stdlib)
        result = self.request('initialize', {'rootUri': pathlib.Path(root).as_uri(),
                              'capabilities': {'workspace': {'workspaceEdit': {'changeAnnotationSupport': {}}}},
                              'initializationOptions': options})
        assert result['capabilities']['positionEncoding'] == 'utf-16'
        self.capabilities = result['capabilities']
        self.notify('initialized', {})

    def read(self):
        try:
            while True:
                headers = {}
                while True:
                    line = self.process.stdout.readline()
                    if not line:
                        self.messages.put(RuntimeError('LSP exited: ' + self.process.stderr.read().decode()))
                        return
                    if line in (b'\r\n', b'\n'):
                        break
                    key, value = line.decode().split(':', 1)
                    headers[key.lower()] = value.strip()
                data = self.process.stdout.read(int(headers['content-length']))
                self.messages.put(json.loads(data))
        except BaseException as error:
            self.messages.put(error)

    def send(self, message):
        data = json.dumps(message, ensure_ascii=False).encode()
        self.process.stdin.write(f'Content-Length: {len(data)}\r\n\r\n'.encode() + data)
        self.process.stdin.flush()

    def notify(self, method, params):
        self.send({'jsonrpc': '2.0', 'method': method, 'params': params})

    def request(self, method, params):
        self.sequence += 1
        expected = self.sequence
        self.send({'jsonrpc': '2.0', 'id': expected, 'method': method, 'params': params})
        while True:
            message = self.messages.get(timeout=REPLY_SECONDS)
            if isinstance(message, BaseException):
                raise message
            if message.get('id') == expected:
                if 'error' in message:
                    raise AssertionError(message['error'])
                return message.get('result')
            self.notifications.append(message)

    def open(self, path, source, version=1):
        self.notify('textDocument/didOpen', {'textDocument': {'uri': path.as_uri(),
                    'languageId': 'neura', 'version': version, 'text': source}})

    def close(self):
        if self.process.poll() is None:
            self.request('shutdown', {})
            self.notify('exit', {})
            self.process.stdin.close()
            assert self.process.wait(timeout=10) == 0
        self.process.stdout.close()
        self.process.stderr.close()


def params(path, line=0, character=0):
    return {'textDocument': {'uri': path.as_uri()}, 'position': {'line': line, 'character': character}}


def link_directory(link, target):
    """A symbolic link to a directory; on Windows, where creating one needs a
    privilege, a junction, which does not."""
    try:
        link.symlink_to(target, target_is_directory=True)
    except OSError:
        if os.name != 'nt':
            raise
        import _winapi
        _winapi.CreateJunction(str(target), str(link))


class LanguageServerTests(unittest.TestCase):
    def setUp(self):
        self.directory = tempfile.TemporaryDirectory(prefix='neura-lsp-')
        self.root = pathlib.Path(self.directory.name).resolve()
        self.client = Client(self.root)

    def tearDown(self):
        self.client.close()
        self.directory.cleanup()

    def test_unparsable_message_gets_a_parse_error_and_the_server_keeps_serving(self):
        # The JSON reader stops at 128 levels; a message nested deeper, or one that is not JSON, is answered with
        # JSON-RPC's parse error and a null id, and the next message is served.
        deep = b'{"jsonrpc":"2.0","id":99,"method":"initialize","params":{"x":' + b'[' * 200 + b']' * 200 + b'}}'
        for body in (deep, b'{"jsonrpc": "2.0", "id": 98, '):
            self.client.process.stdin.write(f'Content-Length: {len(body)}\r\n\r\n'.encode() + body)
            self.client.process.stdin.flush()
            message = self.client.messages.get(timeout=REPLY_SECONDS)
            while not isinstance(message, BaseException) and 'id' not in message:
                self.client.notifications.append(message)
                message = self.client.messages.get(timeout=REPLY_SECONDS)
            self.assertNotIsInstance(message, BaseException)
            self.assertIsNone(message['id'])
            self.assertEqual(message['error']['code'], -32700)
        path = self.root / 'after.nra'
        self.client.open(path, 'let value = 1;\n')
        symbols = self.client.request('textDocument/documentSymbol', {'textDocument': {'uri': path.as_uri()}})
        self.assertIsInstance(symbols, list)

    def test_a_lone_surrogate_escape_is_answered_and_the_server_keeps_serving(self):
        # `\udcff` escapes half of a UTF-16 pair, which no text holds: the message is answered, as one that is
        # not JSON is, and the next message is served.
        for body in (b'{"jsonrpc":"2.0","id":97,"method":"textDocument/hover","params":{"x":"\\udcff"}}',
                     b'{"jsonrpc":"2.0","id":96,"method":"initialize\\udcff","params":{}}'):
            self.send_raw(body)
            message = self.next_reply()
            self.assertIn(message['id'], (None, 96, 97))
            self.assertIn(message['error']['code'], (-32700, -32600, -32601))
        path = self.root / 'after.nra'
        self.client.open(path, 'let value = 1;\n')
        symbols = self.client.request('textDocument/documentSymbol', {'textDocument': {'uri': path.as_uri()}})
        self.assertIsInstance(symbols, list)

    def send_raw(self, body):
        self.client.process.stdin.write(f'Content-Length: {len(body)}\r\n\r\n'.encode() + body)
        self.client.process.stdin.flush()

    def next_reply(self):
        message = self.client.messages.get(timeout=REPLY_SECONDS)
        while not isinstance(message, BaseException) and 'id' not in message:
            self.client.notifications.append(message)
            message = self.client.messages.get(timeout=REPLY_SECONDS)
        self.assertNotIsInstance(message, BaseException)
        return message

    def test_json_that_is_not_a_request_gets_invalid_request_and_the_server_keeps_serving(self):
        # A whole frame of JSON that is not a request or notification is answered with JSON-RPC's invalid request,
        # with its id when it has a usable one and null otherwise; batches are not supported. Before, a message
        # that was not an object ended the server.
        cases = [(b'[]', None), (b'42', None), (b'"x"', None), (b'true', None), (b'null', None), (b'{}', None),
                 (b'{"jsonrpc":"2.0","method":5}', None), (b'{"jsonrpc":"2.0","id":1}', 1),
                 (b'{"jsonrpc":"2.0","id":"k","method":7}', 'k'),
                 (b'{"jsonrpc":"2.0","id":{"a":1},"method":"x"}', None),
                 (b'[{"jsonrpc":"2.0","id":7,"method":"shutdown"}]', None)]
        for body, id in cases:
            with self.subTest(body=body):
                self.send_raw(body)
                message = self.next_reply()
                self.assertEqual(message['id'], id)
                self.assertEqual(message['error']['code'], -32600)
        # A response is not answered (the server sends no requests); the next reply is the next request's.
        self.send_raw(b'{"jsonrpc":"2.0","id":5,"result":null}')
        path = self.root / 'after-invalid.nra'
        self.client.open(path, 'let value = 1;\n')
        symbols = self.client.request('textDocument/documentSymbol', {'textDocument': {'uri': path.as_uri()}})
        self.assertIsInstance(symbols, list)
        self.assertFalse([n for n in self.client.notifications if n.get('id') == 5])

    # External templates: an error inside one has no open document to show in, so the server publishes it under
    # the template's own address, and clears it there.
    def template_diagnostics(self, template):
        """The diagnostics of each publication for `template`, oldest first, after the server has caught up."""
        self.client.request('workspace/symbol', {'query': 'view'})
        return [n['params']['diagnostics'] for n in self.client.notifications
                if n.get('method') == 'textDocument/publishDiagnostics' and n['params']['uri'] == template.as_uri()]

    def open_template_program(self, name='app.nra', version=1):
        path = self.root / name
        source = 'let view = html() from "./t.html";\n'
        path.write_text(source)
        self.client.open(path, source, version)
        return path, source

    def test_an_error_in_an_external_template_is_published_for_the_template(self):
        template = self.root / 't.html'
        template.write_text('<p>\n  {missing}\n</p>\n')
        self.open_template_program()
        published = self.template_diagnostics(template)
        self.assertTrue(published, 'nothing was published for the template')
        [diagnostic] = published[-1]
        self.assertEqual(diagnostic['code'], 'E0304')
        self.assertEqual(diagnostic['range'], {'start': {'line': 1, 'character': 3},
                                               'end': {'line': 1, 'character': 10}})

    def test_fixing_an_external_template_clears_its_diagnostics(self):
        template = self.root / 't.html'
        template.write_text('<p>{missing}</p>\n')
        path, source = self.open_template_program()
        self.assertTrue(self.template_diagnostics(template)[-1])
        template.write_text('<p>fixed</p>\n')
        self.client.notify('textDocument/didChange', {'textDocument': {'uri': path.as_uri(), 'version': 2},
                                                      'contentChanges': [{'text': source}]})
        self.assertEqual(self.template_diagnostics(template)[-1], [])

    def test_closing_the_importing_document_clears_the_template(self):
        template = self.root / 't.html'
        template.write_text('<p>{missing}</p>\n')
        path, _ = self.open_template_program()
        self.assertTrue(self.template_diagnostics(template)[-1])
        self.client.notify('textDocument/didClose', {'textDocument': {'uri': path.as_uri()}})
        self.assertEqual(self.template_diagnostics(template)[-1], [])

    def test_two_programs_sharing_a_template_do_not_clear_each_other(self):
        template = self.root / 't.html'
        template.write_text('<p>{missing}</p>\n')
        first, _ = self.open_template_program('first.nra')
        self.open_template_program('second.nra')
        self.client.notify('textDocument/didClose', {'textDocument': {'uri': first.as_uri()}})
        [diagnostic] = self.template_diagnostics(template)[-1]
        self.assertEqual(diagnostic['code'], 'E0304')

    def test_an_error_in_an_external_stylesheet_is_published_for_it_and_cleared(self):
        stylesheet = self.root / 's.css'
        stylesheet.write_text('p { color: red;\n')
        path = self.root / 'app.nra'
        source = 'const Page = css from "./s.css";\n'
        path.write_text(source)
        self.client.open(path, source)
        [diagnostic] = self.template_diagnostics(stylesheet)[-1]
        self.assertEqual(diagnostic['code'], 'E0253')
        self.assertEqual(diagnostic['range'], {'start': {'line': 0, 'character': 2},
                                               'end': {'line': 0, 'character': 3}})
        stylesheet.write_text('p { color: red; }\n')
        self.client.notify('textDocument/didChange', {'textDocument': {'uri': path.as_uri(), 'version': 2},
                                                      'contentChanges': [{'text': source}]})
        self.assertEqual(self.template_diagnostics(stylesheet)[-1], [])

    def test_a_template_open_in_the_editor_is_published_once_and_follows_its_text(self):
        template = self.root / 't.html'
        template.write_text('<p>fine</p>\n')
        self.open_template_program()
        self.assertEqual(self.template_diagnostics(template), [])
        # Opened and broken in the editor, without saving: its text is the editor's.
        self.client.notify('textDocument/didOpen', {'textDocument': {'uri': template.as_uri(), 'languageId': 'html',
                           'version': 1, 'text': '<p>{missing}</p>\n'}})
        published = self.template_diagnostics(template)
        self.assertTrue(published)
        [diagnostic] = published[-1]
        self.assertEqual(diagnostic['code'], 'E0304')
        self.assertEqual(diagnostic['range'], {'start': {'line': 0, 'character': 4},
                                               'end': {'line': 0, 'character': 11}})
        self.client.notify('textDocument/didChange', {'textDocument': {'uri': template.as_uri(), 'version': 2},
                                                      'contentChanges': [{'text': '<p>fixed</p>\n'}]})
        self.assertEqual(self.template_diagnostics(template)[-1], [])
        # Closed with the error back in the editor's text but not on disk: the disk's text is analyzed again.
        self.client.notify('textDocument/didChange', {'textDocument': {'uri': template.as_uri(), 'version': 3},
                                                      'contentChanges': [{'text': '<p>{missing}</p>\n'}]})
        self.assertTrue(self.template_diagnostics(template)[-1])
        self.client.notify('textDocument/didClose', {'textDocument': {'uri': template.as_uri()}})
        self.assertEqual(self.template_diagnostics(template)[-1], [])

    # Which documents are roots, analyzed as programs of their own: one whose path ends in .nra, whatever
    # languageId the client opened it with or if the server learns of it in another way, and one of another
    # extension that the client opened as languageId "neura". Any other file is analyzed only through the programs
    # that import it.
    def test_a_template_with_another_extension_opened_first_waits_for_its_importer(self):
        template = self.root / 't.view'
        template.write_text('<p>{missing}</p>\n')
        self.client.notify('textDocument/didOpen', {'textDocument': {'uri': template.as_uri(), 'languageId': 'html',
                           'version': 1, 'text': '<p>{missing}</p>\n'}})
        self.assertFalse([d for d in self.template_diagnostics(template) if d])
        path = self.root / 'app.nra'
        source = 'let view = html() from "./t.view";\n'
        path.write_text(source)
        self.client.open(path, source)
        [diagnostic] = self.template_diagnostics(template)[-1]
        self.assertEqual(diagnostic['code'], 'E0304')

    def test_a_nra_file_is_a_root_whatever_its_language_id(self):
        # A generic client sends its own name for the language, or none.
        for index, language in enumerate(('nra', 'plaintext', '')):
            path = self.root / f'p{index}.nra'
            path.write_text('let x: int32 = missing;\n')
            self.client.notify('textDocument/didOpen', {'textDocument': {'uri': path.as_uri(), 'languageId': language,
                               'version': 1, 'text': path.read_text()}})
            [diagnostic] = self.template_diagnostics(path)[-1]
            self.assertEqual(diagnostic['code'], 'E0304', language)
        # Another extension is a root when it was opened as "neura".
        other = self.root / 'script.txt'
        other.write_text('let x: int32 = missing;\n')
        self.client.notify('textDocument/didOpen', {'textDocument': {'uri': other.as_uri(), 'languageId': 'neura',
                           'version': 1, 'text': other.read_text()}})
        [diagnostic] = self.template_diagnostics(other)[-1]
        self.assertEqual(diagnostic['code'], 'E0304')

    def test_a_nra_file_learned_of_without_didopen_is_a_root(self):
        # Saved without being opened: its own errors are published. A file of another extension is not analyzed.
        program = self.root / 'saved.nra'
        program.write_text('let x: int32 = missing;\n')
        other = self.root / 'saved.view'
        other.write_text('let x: int32 = missing;\n')
        for path in (program, other):
            self.client.notify('textDocument/didSave', {'textDocument': {'uri': path.as_uri()}})
        [diagnostic] = self.template_diagnostics(program)[-1]
        self.assertEqual(diagnostic['code'], 'E0304')
        self.assertFalse([d for d in self.template_diagnostics(other) if d])
        # An open program stays a root when a watched file changes: it is analyzed again and its error goes.
        opened = self.root / 'opened.nra'
        opened.write_text('import Lib as lib;\nlet x = lib.value();\n')
        module = self.root / 'lib.nra'
        module.write_text(self.BROKEN_MODULE)
        self.client.open(opened, opened.read_text())
        self.assertTrue(self.template_diagnostics(module)[-1])
        module.write_text(self.BROKEN_MODULE.replace('missing', '1'))
        self.client.notify('workspace/didChangeWatchedFiles', {'changes': [{'uri': module.as_uri(), 'type': 2}]})
        self.assertEqual(self.template_diagnostics(module)[-1], [])
        self.assertEqual(self.template_diagnostics(opened)[-1], [])

    # An imported user .nra file the editor has not opened is published the same way.
    BROKEN_MODULE = 'let Lib = module (\n    export let value = func -> int32 => missing;\n);\n'

    def open_module_program(self, name='app.nra', version=1):
        path = self.root / name
        source = 'import Lib as lib;\nlet x = lib.value();\n'
        path.write_text(source)
        self.client.open(path, source, version)
        return path, source

    def test_an_error_in_an_unopened_imported_module_is_published_for_it(self):
        module = self.root / 'lib.nra'
        module.write_text(self.BROKEN_MODULE)
        self.open_module_program()
        [diagnostic] = self.template_diagnostics(module)[-1]
        self.assertEqual(diagnostic['code'], 'E0304')
        self.assertEqual(diagnostic['range'], {'start': {'line': 1, 'character': 40},
                                               'end': {'line': 1, 'character': 47}})

    def test_fixing_an_unopened_imported_module_clears_its_diagnostics(self):
        module = self.root / 'lib.nra'
        module.write_text(self.BROKEN_MODULE)
        path, source = self.open_module_program()
        self.assertTrue(self.template_diagnostics(module)[-1])
        module.write_text(self.BROKEN_MODULE.replace('missing', '1'))
        self.client.notify('textDocument/didChange', {'textDocument': {'uri': path.as_uri(), 'version': 2},
                                                      'contentChanges': [{'text': source}]})
        self.assertEqual(self.template_diagnostics(module)[-1], [])

    def test_closing_the_importing_document_clears_the_module(self):
        module = self.root / 'lib.nra'
        module.write_text(self.BROKEN_MODULE)
        path, _ = self.open_module_program()
        self.assertTrue(self.template_diagnostics(module)[-1])
        self.client.notify('textDocument/didClose', {'textDocument': {'uri': path.as_uri()}})
        self.assertEqual(self.template_diagnostics(module)[-1], [])

    def test_two_programs_sharing_a_module_do_not_clear_each_other(self):
        module = self.root / 'lib.nra'
        module.write_text(self.BROKEN_MODULE)
        first, _ = self.open_module_program('first.nra')
        self.open_module_program('second.nra')
        self.client.notify('textDocument/didClose', {'textDocument': {'uri': first.as_uri()}})
        [diagnostic] = self.template_diagnostics(module)[-1]
        self.assertEqual(diagnostic['code'], 'E0304')

    def test_unsaved_symbols_completion_hover_and_tokens(self):
        path = self.root / 'new.nra'
        source = ('/// @brief Keep a value.\n'
                  'const identity = func(value: int32) -> int32 {\n'
                  '    let answer = value;\n'
                  '    return answer;\n'
                  '};\n'
                  'const compute = func -> int32 => identity(42);\n')
        self.client.open(path, source)
        symbols = self.client.request('textDocument/documentSymbol', params(path))
        self.assertEqual([s['name'] for s in symbols], ['identity', 'compute'])
        self.assertIn('value', [s['name'] for s in symbols[0]['children']])
        hover = self.client.request('textDocument/hover', params(path, 3, 12))
        self.assertIn('int32', hover['contents']['value'])
        completion = self.client.request('textDocument/completion', params(path, 3, 11))
        self.assertIn('answer', [item['label'] for item in completion['items']])
        tokens = self.client.request('textDocument/semanticTokens/full', params(path))['data']
        self.assertTrue(tokens)
        self.assertEqual(len(tokens) % 5, 0)
        self.assertFalse(any(n.get('params', {}).get('diagnostics') for n in self.client.notifications
                             if n.get('method') == 'textDocument/publishDiagnostics'))
        doc = self.client.request('neura/declarationDocumentation', params(path, 1, 7))
        self.assertEqual(doc['parameters'], ['value'])
        self.assertIn('Keep a value', doc['documentation']['text'])

    def test_incomplete_source_retains_other_declarations_and_quick_fix(self):
        path = self.root / 'broken.nra'
        source = 'let first = 1;\nlet missing = 2\nlet third = 3;\n'
        self.client.open(path, source)
        symbols = self.client.request('textDocument/documentSymbol', params(path))
        self.assertIn('first', [s['name'] for s in symbols])
        self.assertIn('third', [s['name'] for s in symbols])
        actions = self.client.request('textDocument/codeAction', {
            **params(path), 'range': {'start': {'line': 1, 'character': 15},
                                     'end': {'line': 1, 'character': 15}}, 'context': {'diagnostics': []}})
        self.assertTrue(any(action['kind'] == 'quickfix' for action in actions))
        self.assertTrue(any(action.get('command', {}).get('command') == 'neura.explainDiagnostic'
                            and action['command'].get('arguments') == ['E0201'] for action in actions))
        self.client.notify('textDocument/didChange', {'textDocument': {'uri': path.as_uri(), 'version': 2},
                           'contentChanges': [{'text': source.replace('2\n', '2;\n')}]})
        self.client.request('textDocument/documentSymbol', params(path))
        diagnostics = [n['params']['diagnostics'] for n in self.client.notifications
                       if n.get('method') == 'textDocument/publishDiagnostics']
        self.assertTrue(diagnostics[0])
        self.assertEqual(diagnostics[-1], [])

    def test_optional_reads_offer_quick_fixes(self):
        # A member read through an optional is E0592; its fixes are the optional
        # read `?.` and the unwrap `as C`, and `?.` only where an optional fits.
        entry = 'let Entry = class ( export let ready = true; export let refresh = func {}; );\n'
        called = self.root / 'optional-call.nra'
        returned = self.root / 'optional-return.nra'
        self.client.open(called, entry + 'const maybe = func(entry: Entry? = nil) {\n'
                                         '    entry.refresh();\n'
                                         '};\n')
        self.client.open(returned, entry + 'const maybe = func(entry: Entry? = nil) -> bool {\n'
                                           '    return entry.ready;\n'
                                           '};\n')
        for path in (called, returned):
            self.client.request('textDocument/documentSymbol', params(path))
        diagnostics = [(notification['params']['uri'], diagnostic['code'], diagnostic['severity'])
                       for notification in self.client.notifications
                       if notification.get('method') == 'textDocument/publishDiagnostics'
                       for diagnostic in notification['params']['diagnostics']]
        self.assertEqual(set(diagnostics), {(called.as_uri(), 'E0592', 1), (returned.as_uri(), 'E0592', 1)})

        def fixes(path, line, character):
            position = {'line': line, 'character': character}
            actions = self.client.request('textDocument/codeAction', {
                **params(path), 'range': {'start': position, 'end': position}, 'context': {'diagnostics': []}})
            return {action['title'] for action in actions if action['kind'] == 'quickfix'}

        optional = 'read it only when present, giving an optional'
        unwrap = 'unwrap it, which traps when it is absent'
        self.assertTrue({optional, unwrap} <= fixes(called, 2, 4))
        at_return = fixes(returned, 2, 11)
        self.assertIn(unwrap, at_return)
        self.assertNotIn(optional, at_return)

    def test_unsaved_import_definition_references_and_rename(self):
        module = self.root / 'math.nra'
        main = self.root / 'main.nra'
        module_source = ('let Math = module (\n'
                         '    export let add = func(a: int32, b: int32) -> int32 => a + b;\n'
                         ');\n')
        main_source = ('import Math as math;\n'
                       'const compute = func -> int32 => math.add(2, 3);\n')
        self.client.open(module, module_source)
        self.client.open(main, main_source)
        definition = self.client.request('textDocument/definition', params(main, 1, 38))
        self.assertEqual(definition['uri'], module.as_uri())
        self.assertEqual(definition['range']['start']['line'], 1)
        completion = self.client.request('textDocument/completion', params(main, 1, 38))
        self.assertIn('add', [item['label'] for item in completion['items']])
        refs = self.client.request('textDocument/references', {**params(main, 1, 38),
                                   'context': {'includeDeclaration': True}})
        self.assertEqual({item['uri'] for item in refs}, {module.as_uri(), main.as_uri()})
        rename = self.client.request('textDocument/rename', {**params(main, 1, 38), 'newName': 'sum'})
        self.assertEqual({item['textDocument']['uri'] for item in rename['documentChanges']},
                         {module.as_uri(), main.as_uri()})
        self.assertTrue(all(edit['newText'] == 'sum' for item in rename['documentChanges'] for edit in item['edits']))

    def test_import_statements_in_definition_tokens_and_rename(self):
        module = self.root / 'math.nra'
        main = self.root / 'main.nra'
        wildcard = self.root / 'wildcard.nra'
        module_source = ('let Math = module (\n'
                         '    export let add = func(a: int32, b: int32) -> int32 => a + b;\n'
                         ');\n')
        main_source = ('import Math;\n'
                       'const compute = func -> int32 => Math.add(2, 3);\n')
        wildcard_source = ('import * from Math;\n'
                           'const compute = func -> int32 => add(4, 5);\n')
        self.client.open(module, module_source)
        self.client.open(main, main_source)
        self.client.open(wildcard, wildcard_source)
        names = [symbol['name'] for symbol in self.client.request('textDocument/documentSymbol', params(main))]
        self.assertEqual(names, ['Math', 'compute'])
        # `import * from Math;` binds no name: its words are keywords, not a declaration.
        data = self.client.request('textDocument/semanticTokens/full', params(wildcard))['data']
        line = column = 0
        tokens = {}
        for index in range(0, len(data), 5):
            line += data[index]
            column = data[index + 1] if data[index] else column + data[index + 1]
            tokens[(line, column)] = (data[index + 2], data[index + 3], data[index + 4])
        self.assertEqual(tokens[(0, 0)], (6, 14, 0))
        self.assertEqual(tokens[(0, 9)], (4, 14, 0))
        # `from` is the word only after `*`, `}` or `extensions`: a listed name or an alias spelled so is a name.
        words = self.root / 'words.nra'
        listed = self.root / 'listed.nra'
        self.client.open(words, 'let Words = module (\n    export let from = func -> int32 => 1;\n);\n')
        self.client.open(listed, 'import { from, from as other } from Words;\nconst one = func -> int32 => from() + other();\n')
        data = self.client.request('textDocument/semanticTokens/full', params(listed))['data']
        line = column = 0
        keywords = set()
        for index in range(0, len(data), 5):
            line += data[index]
            column = data[index + 1] if data[index] else column + data[index + 1]
            if data[index + 3] == 14:
                keywords.add((line, column, data[index + 2]))
        self.assertEqual({entry for entry in keywords if entry[0] == 0}, {(0, 0, 6), (0, 20, 2), (0, 31, 4)})
        # On the segment that `import Math;` binds, the definition is the module's.
        definition = self.client.request('textDocument/definition', params(main, 0, 8))
        self.assertEqual(definition['uri'], module.as_uri())
        definition = self.client.request('textDocument/definition', params(main, 1, 34))
        self.assertEqual((definition['uri'], definition['range']['start']), (main.as_uri(), {'line': 0, 'character': 7}))
        # Renaming the binding keeps the path and names the binding with 'as'.
        rename = self.client.request('textDocument/rename', {**params(main, 1, 34), 'newName': 'm'})
        edits = {item['textDocument']['uri']: item['edits'] for item in rename['documentChanges']}
        self.assertEqual(set(edits), {main.as_uri()})
        self.assertIn({'range': {'start': {'line': 0, 'character': 11}, 'end': {'line': 0, 'character': 11}},
                       'newText': ' as m'}, edits[main.as_uri()])
        self.assertEqual(sorted(edit['newText'] for edit in edits[main.as_uri()]), [' as m', 'm'])

    # docs/lang/Modules.md, Imports: `import { A, B as C } from M;` lists
    # names. A listed name is a reference to the export; the name after
    # `as` is a binding of the file, whose uses refer to it.
    LISTED_WORDS = ('let Words = module (\n'
                    '    /// Says hello.\n'
                    '    export let hello = func() -> string => "hi";\n'
                    '    export let bye = func() -> string => "bye";\n'
                    '    export let later = func() -> string => "later";\n'
                    ');\n')
    LISTED_MAIN = ('import { hello as greet, bye } from Words;\n'
                   'import { print_line } from Std.Io.Console;\n'
                   'const use = func() -> string => greet() + bye();\n'
                   'const say = func() { print_line(greet()); };\n'
                   'const more = func() -> string => bye();\n')

    @staticmethod
    def at(source, line, word, nth=0):
        text = source.split('\n')[line]
        column = -1
        for _ in range(nth + 1):
            column = text.index(word, column + 1)
        return line, column

    def open_listed(self):
        words, main = self.root / 'words.nra', self.root / 'main.nra'
        self.client.open(words, self.LISTED_WORDS)
        self.client.open(main, self.LISTED_MAIN)
        return words, main

    def test_listed_import_names_navigate_hover_and_highlight(self):
        words, main = self.open_listed()
        source = self.LISTED_MAIN
        position = lambda line, column: {'line': line, 'character': column}

        def definition(line, word, nth=0, path=main):
            found = self.client.request('textDocument/definition', params(path, *self.at(source, line, word, nth)))
            self.assertIsNotNone(found, (line, word, nth))
            return found['uri'], found['range']['start']

        alias = position(*self.at(source, 0, 'greet'))
        hello = position(*self.at(self.LISTED_WORDS, 2, 'hello'))
        bye = position(*self.at(self.LISTED_WORDS, 3, 'bye'))
        # A use of an alias is defined at the alias; the alias and the listed
        # names at the export.
        self.assertEqual(definition(2, 'greet'), (main.as_uri(), alias))
        self.assertEqual(definition(3, 'greet'), (main.as_uri(), alias))
        self.assertEqual(definition(0, 'greet'), (words.as_uri(), hello))
        self.assertEqual(definition(0, 'hello'), (words.as_uri(), hello))
        self.assertEqual(definition(0, 'bye'), (words.as_uri(), bye))
        self.assertEqual(definition(2, 'bye'), (words.as_uri(), bye))
        library = definition(1, 'print_line')
        self.assertTrue(library[0].endswith('/std/io/console.nra'), library)
        self.assertEqual(definition(3, 'print_line'), library)

        def hover(line, word):
            return self.client.request('textDocument/hover', params(main, *self.at(source, line, word)))['contents']['value']

        for line, word in ((2, 'greet'), (0, 'greet')):
            text = hover(line, word)
            self.assertIn('hello() -> string', text)
            self.assertIn('Says hello.', text)
            self.assertIn('`greet` is `hello`, imported from `Words`', text)
        self.assertIn('hello() -> string', hover(0, 'hello'))
        self.assertIn('bye() -> string', hover(0, 'bye'))
        self.assertIn('print_line(s: string)', hover(1, 'print_line'))

        def references(line, word):
            found = self.client.request('textDocument/references', {
                **params(main, *self.at(source, line, word)), 'context': {'includeDeclaration': True}})
            return sorted((pathlib.Path(item['uri']).name if item['uri'].startswith('file:') else item['uri'],
                           item['range']['start']['line'], item['range']['start']['character']) for item in found)

        uses = [('main.nra', 0, 18), ('main.nra', 2, 32), ('main.nra', 3, 32)]
        self.assertEqual(references(0, 'greet'), uses)
        self.assertEqual(references(3, 'greet'), uses)
        self.assertEqual(references(0, 'hello'), [('main.nra', 0, 9), ('words.nra', 2, 15)])
        self.assertEqual(references(4, 'bye'), [('main.nra', 0, 25), ('main.nra', 2, 42), ('main.nra', 4, 33),
                                                ('words.nra', 3, 15)])

        def highlights(line, word):
            found = self.client.request('textDocument/documentHighlight', params(main, *self.at(source, line, word)))
            return sorted((item['range']['start']['line'], item['range']['start']['character']) for item in found)

        self.assertEqual(highlights(2, 'greet'), [(0, 18), (2, 32), (3, 32)])
        self.assertEqual(highlights(0, 'greet'), [(0, 18), (2, 32), (3, 32)])
        self.assertEqual(highlights(0, 'hello'), [(0, 9)])
        self.assertEqual(highlights(0, 'bye'), [(0, 25), (2, 42), (4, 33)])
        self.assertEqual(highlights(1, 'print_line'), [(1, 9), (3, 21)])
        # The alias, the listed names and their uses are the export's kind of
        # token: function (11); nothing in the file is published as an error.
        data = self.client.request('textDocument/semanticTokens/full', params(main))['data']
        line = column = 0
        tokens = {}
        for index in range(0, len(data), 5):
            line += data[index]
            column = data[index + 1] if data[index] else column + data[index + 1]
            tokens[(line, column)] = data[index + 3]
        for place in ((0, 9), (0, 18), (0, 25), (1, 9), (2, 32), (2, 42), (3, 21), (3, 32)):
            self.assertEqual(tokens.get(place), 11, place)
        self.assertEqual(self.published(main), [])
        # Signature help on a call through an alias is the export's.
        help = self.client.request('textDocument/signatureHelp', params(main, 3, 38))
        self.assertEqual(help['signatures'][0]['label'], 'hello() -> string')

    def test_listed_import_names_in_completion(self):
        words, main = self.open_listed()
        labels = lambda path, line, column: [item['label'] for item in self.client.request(
            'textDocument/completion', params(path, line, column))['items']]
        # In a body: the alias and the names listed without one, never the
        # export an alias renames or one the list leaves out.
        offered = labels(main, *self.at(self.LISTED_MAIN, 4, 'bye'))
        for name in ('greet', 'bye', 'print_line'):
            self.assertIn(name, offered)
        self.assertNotIn('hello', offered)
        self.assertNotIn('later', offered)
        self.assertIn('bye', labels(main, 4, 34))
        # In the braces: the exports of the module that the list does not
        # name yet; after `as`, or without the path after the braces, nothing.
        cases = (('import { h } from Words;\n', 10, ['hello']),
                 ('import {  } from Words;\n', 9, ['bye', 'hello', 'later']),
                 ('import { hello as greet,  } from Words;\n', 25, ['bye', 'later']),
                 ('import { hello, b } from Words;\n', 17, ['bye']),
                 ('import { pr } from Std.Io.Console;\n', 11, ['print', 'print_line', 'println']),
                 ('import { hello as g } from Words;\n', 19, []),
                 ('import { he', 11, []),
                 ('import { he }', 11, []))
        for index, (text, column, expected) in enumerate(cases):
            with self.subTest(text=text):
                path = self.root / f'braces{index}.nra'
                self.client.open(path, text)
                self.assertEqual(sorted(labels(path, 0, column)), expected)

    def test_private_namesakes_are_separate_symbols(self):
        # docs/lang/Polymorphism.md, Private members: Base's helper and
        # Derived's helper are two members. References and rename of one,
        # from its declaration or from a call, touch no use of the other.
        source = ('let Base = class (\n'
                  '    let helper = func() -> int => 1;\n'
                  '    export let run = func() -> int => helper();\n'
                  '    export let other_run = func(other: Base) -> int => other.helper();\n'
                  ');\n'
                  'let Derived = class : Base (\n'
                  '    let helper = func() -> int => 2;\n'
                  '    export let own = func() -> int => helper();\n'
                  ');\n')
        path = self.root / 'private.nra'
        self.client.open(path, source)

        def places(method, line, word, nth=0, **extra):
            result = self.client.request(method, {**params(path, *self.at(source, line, word, nth)), **extra})
            if method == 'textDocument/rename':
                return sorted((edit['range']['start']['line'], edit['range']['start']['character'])
                              for change in result['documentChanges'] for edit in change['edits'])
            return sorted((item['range']['start']['line'], item['range']['start']['character']) for item in result)

        base = [self.at(source, 1, 'helper'), self.at(source, 2, 'helper'), self.at(source, 3, 'helper')]
        derived = [self.at(source, 6, 'helper'), self.at(source, 7, 'helper')]
        context = {'context': {'includeDeclaration': True}}
        for line in (1, 2, 3):
            self.assertEqual(places('textDocument/references', line, 'helper', **context), base)
            self.assertEqual(places('textDocument/rename', line, 'helper', newName='step'), base)
        for line in (6, 7):
            self.assertEqual(places('textDocument/references', line, 'helper', **context), derived)
            self.assertEqual(places('textDocument/rename', line, 'helper', newName='step'), derived)

    def test_rename_of_listed_import_names(self):
        words, main = self.open_listed()
        source = self.LISTED_MAIN

        def rename(line, word, name):
            result = self.client.request('textDocument/rename', {**params(main, *self.at(source, line, word)),
                                                                 'newName': name})
            return sorted((pathlib.Path(change['textDocument']['uri']).name, edit['range']['start']['line'],
                           edit['range']['start']['character'], edit['newText'])
                          for change in result['documentChanges'] for edit in change['edits'])

        # An alias renames with its uses, and nothing of the module.
        self.assertEqual(rename(2, 'greet', 'salute'), [('main.nra', 0, 18, 'salute'), ('main.nra', 2, 32, 'salute'),
                                                         ('main.nra', 3, 32, 'salute')])
        self.assertEqual(rename(0, 'greet', 'salute'), rename(3, 'greet', 'salute'))
        # The name an alias renames is the export's: the declaration and the
        # listed name are renamed, the alias and its uses are not.
        self.assertEqual(rename(0, 'hello', 'hi'), [('main.nra', 0, 9, 'hi'), ('words.nra', 2, 15, 'hi')])
        # A name listed without `as` binds no name of its own: renaming it
        # renames the export, the listed name and every use, as from the
        # declaration.
        expected = [('main.nra', 0, 25, 'farewell'), ('main.nra', 2, 42, 'farewell'),
                    ('main.nra', 4, 33, 'farewell'), ('words.nra', 3, 15, 'farewell')]
        self.assertEqual(rename(0, 'bye', 'farewell'), expected)
        self.assertEqual(rename(4, 'bye', 'farewell'), expected)
        prepared = self.client.request('textDocument/prepareRename', params(main, *self.at(source, 2, 'greet')))
        self.assertEqual(prepared['placeholder'], 'greet')
        # A library name stays where it is, at the listed name and at a use.
        for line in (1, 3):
            with self.subTest(line=line):
                with self.assertRaises(AssertionError) as raised:
                    rename(line, 'print_line', 'show')
                self.assertIn("is declared in the standard library, which a rename does not edit", str(raised.exception))
        # `import { hello as hello }`: the uses are the alias's.
        same = self.root / 'same.nra'
        self.client.open(same, 'import { hello as hello } from Words;\nconst one = func() -> string => hello();\n')
        found = self.client.request('textDocument/definition', params(same, 1, 33))
        self.assertEqual((found['uri'], found['range']['start']), (same.as_uri(), {'line': 0, 'character': 18}))
        result = self.client.request('textDocument/rename', {**params(same, 1, 33), 'newName': 'hey'})
        self.assertEqual(sorted((edit['range']['start']['line'], edit['range']['start']['character'])
                                for change in result['documentChanges'] for edit in change['edits']),
                         [(0, 18), (1, 32)])

    def test_command_line_rename_of_listed_import_names(self):
        # `neura rename` does what the editor's rename does: an alias with its
        # uses, a name listed without `as` with its export, and a library
        # name not at all.
        (self.root / 'words.nra').write_text(self.LISTED_WORDS)
        main = self.root / 'main.nra'
        main.write_text(self.LISTED_MAIN)
        rename = lambda *arguments: subprocess.run([BINARY, 'rename', *arguments], capture_output=True, text=True,
                                                   cwd=self.root)
        result = rename('main.nra', '3:33', 'salute')
        self.assertEqual(result.returncode, 0, result.stderr)
        self.assertIn('applied 3 edits to 1 file', result.stderr)
        self.assertEqual(main.read_text(), self.LISTED_MAIN.replace('greet', 'salute'))
        self.assertEqual((self.root / 'words.nra').read_text(), self.LISTED_WORDS)
        result = rename('main.nra', '1:27', 'farewell')
        self.assertEqual(result.returncode, 0, result.stderr)
        self.assertIn('applied 4 edits to 2 files', result.stderr)
        self.assertIn('export let farewell = func', (self.root / 'words.nra').read_text())
        self.assertIn('import { hello as salute, farewell } from Words;', main.read_text())
        before = main.read_text()
        result = rename('main.nra', '2:10', 'show')
        self.assertEqual(result.returncode, 1)
        self.assertIn("is declared in the standard library, which a rename does not edit", result.stderr)
        self.assertEqual(main.read_text(), before)
        check = subprocess.run([BINARY, 'check', '-I', '.', 'main.nra'], capture_output=True, text=True, cwd=self.root)
        self.assertEqual(check.returncode, 0, check.stderr)

    SHAPES = ('let Shapes = module (\n'
              '    export const Point = record (x: int, y: int);\n'
              '    export const Colour = enum (Red, Green, Blue);\n'
              '    export let Box = class<T> (\n'
              '        export let value: T?;\n'
              '    );\n'
              '    export let Thing = class (\n'
              '        export let size: int = 0;\n'
              '    );\n'
              '    export let write = func(text: string) -> int {\n'
              '        return 1;\n'
              '    } or func(text: string, count: int) -> int {\n'
              '        return count;\n'
              '    };\n'
              ');\n')
    SHAPES_USER = ('import { Point, Colour as Hue, Box, Thing as Item, write } from Shapes;\n'
                   'const Tint = enum (Red, Green, Blue);\n'
                   'const hue = func(c: Hue) -> int {\n'
                   '    return match (c) {\n'
                   '        Hue.Red => 1,\n'
                   '        Hue.Green => 2,\n'
                   '        Hue.Blue => 3,\n'
                   '    };\n'
                   '};\n'
                   'const mk = func() -> int {\n'
                   '    let p = Point(1, 2);\n'
                   '    let i = new Item();\n'
                   '    let q: Box<Hue>? = nil;\n'
                   '    return write("a") + write("b", 2) + p.x + i.size;\n'
                   '};\n')

    def rename_edits(self, path, source, line, word, name, nth=0, client=None):
        client = client or self.client
        result = client.request('textDocument/rename', {**params(path, *self.at(source, line, word, nth)),
                                                        'newName': name})
        return sorted((pathlib.Path(change['textDocument']['uri']).name, edit['range']['start']['line'],
                       edit['range']['start']['character'], edit['newText'])
                      for change in result['documentChanges'] for edit in change['edits'])

    def rename_refusal(self, path, source, line, word, name, nth=0):
        with self.assertRaises(AssertionError) as raised:
            self.rename_edits(path, source, line, word, name, nth)
        return str(raised.exception)

    def test_an_alias_is_one_symbol_in_type_and_value_positions(self):
        shapes, user = self.root / 'shapes.nra', self.root / 'user.nra'
        self.client.open(shapes, self.SHAPES)
        self.client.open(user, self.SHAPES_USER)
        source = self.SHAPES_USER
        self.assertEqual(self.published(user), [])
        hue = [('user.nra', 0, 26), ('user.nra', 2, 20), ('user.nra', 4, 8), ('user.nra', 5, 8), ('user.nra', 6, 8),
               ('user.nra', 12, 15)]

        def references(line, word, nth=0, path=user, text=source):
            found = self.client.request('textDocument/references', {
                **params(path, *self.at(text, line, word, nth)), 'context': {'includeDeclaration': True}})
            return sorted((pathlib.Path(item['uri']).name, item['range']['start']['line'],
                           item['range']['start']['character']) for item in found)

        # The alias in a parameter type, a type argument and a match arm is
        # the alias; the export is reached only through the listed name.
        for line, word in ((0, 'Hue'), (2, 'Hue'), (4, 'Hue'), (12, 'Hue')):
            self.assertEqual(references(line, word), hue, (line, word))
        self.assertEqual(references(0, 'Colour'), [('shapes.nra', 2, 17), ('user.nra', 0, 16)])
        found = self.client.request('textDocument/definition', params(user, *self.at(source, 2, 'Hue')))
        self.assertEqual((found['uri'], found['range']['start']), (user.as_uri(), {'line': 0, 'character': 26}))
        found = self.client.request('textDocument/definition', params(user, *self.at(source, 12, 'Hue')))
        self.assertEqual((found['uri'], found['range']['start']), (user.as_uri(), {'line': 0, 'character': 26}))
        # Renaming the alias edits every position; renaming the export leaves
        # the alias's uses, which a declaration of the new name does not
        # capture, as they are.
        self.assertEqual(self.rename_edits(user, source, 2, 'Hue', 'Shade'),
                         [(file, line, column, 'Shade') for file, line, column in hue])
        self.assertEqual(self.rename_edits(user, source, 0, 'Colour', 'Tint'),
                         [('shapes.nra', 2, 17, 'Tint'), ('user.nra', 0, 16, 'Tint')])
        self.assertEqual(self.rename_edits(shapes, self.SHAPES, 2, 'Colour', 'Tint'),
                         [('shapes.nra', 2, 17, 'Tint'), ('user.nra', 0, 16, 'Tint')])
        # A construction by name refers to the record, and `new` to the class: a listed name and an alias rename with it.
        self.assertEqual(self.rename_edits(user, source, 10, 'Point', 'Spot'),
                         [('shapes.nra', 1, 17, 'Spot'), ('user.nra', 0, 9, 'Spot'), ('user.nra', 10, 12, 'Spot')])
        self.assertEqual(self.rename_edits(user, source, 11, 'Item', 'Object'),
                         [('user.nra', 0, 45, 'Object'), ('user.nra', 11, 16, 'Object')])
        # A call of the overload after `or` refers to the group: renaming at
        # either call edits the name the group writes and both calls.
        write = [('shapes.nra', 9, 15, 'put'), ('user.nra', 0, 51, 'put'), ('user.nra', 13, 11, 'put'),
                 ('user.nra', 13, 24, 'put')]
        self.assertEqual(self.rename_edits(user, source, 13, 'write', 'put', 1), write)
        self.assertEqual(self.rename_edits(user, source, 13, 'write', 'put'), write)
        self.assertEqual(self.rename_edits(shapes, self.SHAPES, 9, 'write', 'put'), write)
        found = self.client.request('textDocument/definition', params(user, *self.at(source, 13, 'write', 1)))
        self.assertEqual(found['uri'], shapes.as_uri())
        self.assertEqual(found['range']['start']['line'], 11)

    def test_overload_and_new_under_import_all(self):
        shapes, star = self.root / 'shapes.nra', self.root / 'star.nra'
        source = ('import * from Shapes;\n'
                  'const P2 = record (x: int);\n'
                  'const w2 = func(t: string) -> int => 1 or func(t: string, n: int) -> int => n;\n'
                  'const mk = func() -> int {\n'
                  '    let p = Point(1, 2);\n'
                  '    let q = P2(1);\n'
                  '    return write("x", 2) + w2("a", 1) + w2("b") + p.x + q.x;\n'
                  '};\n')
        self.client.open(shapes, self.SHAPES)
        self.client.open(star, source)
        self.assertEqual(self.published(star), [])
        self.assertEqual(self.rename_edits(star, source, 6, 'write', 'put'),
                         [('shapes.nra', 9, 15, 'put'), ('star.nra', 6, 11, 'put')])
        self.assertEqual(self.rename_edits(star, source, 6, 'w2', 'w3'),
                         [('star.nra', 2, 6, 'w3'), ('star.nra', 6, 27, 'w3'), ('star.nra', 6, 40, 'w3')])
        self.assertEqual(self.rename_edits(star, source, 4, 'Point', 'Spot'),
                         [('shapes.nra', 1, 17, 'Spot'), ('star.nra', 4, 12, 'Spot')])
        self.assertEqual(self.rename_edits(star, source, 5, 'P2', 'Q2'),
                         [('star.nra', 1, 6, 'Q2'), ('star.nra', 5, 12, 'Q2')])

    def test_rename_is_refused_when_a_name_would_resolve_differently(self):
        words, main = self.root / 'words.nra', self.root / 'main.nra'
        source = ('import { hello as greet, bye } from Words;\n'
                  'const top = func() -> string => "top";\n'
                  'const b = func() -> string {\n'
                  '    let tmp = func() -> string => "local";\n'
                  '    return tmp() + greet() + top() + bye();\n'
                  '};\n')
        self.client.open(words, self.LISTED_WORDS)
        self.client.open(main, source)
        self.assertEqual(self.published(main), [])
        # An alias renamed to a name the file declares, or that a local
        # nearer a use declares, would make a use mean that declaration.
        for line, word, name in ((0, 'greet', 'top'), (0, 'greet', 'tmp'), (4, 'greet', 'tmp'), (1, 'top', 'tmp')):
            with self.subTest(word=word, name=name):
                self.assertIn('would change what the name at', self.rename_refusal(main, source, line, word, name))
        # An export renamed from its module to a name that the importing file
        # declares: the listed name would no longer be used by `bye()`.
        message = self.rename_refusal(words, self.LISTED_WORDS, 3, 'bye', 'top')
        self.assertIn('would change what the name at', message)
        self.assertIn('main.nra:5:38', message)
        # The same renames to free names succeed.
        self.assertEqual(self.rename_edits(main, source, 0, 'greet', 'later'),
                         [('main.nra', 0, 18, 'later'), ('main.nra', 4, 19, 'later')])
        self.assertEqual(self.rename_edits(words, self.LISTED_WORDS, 3, 'bye', 'farewell'),
                         [('main.nra', 0, 25, 'farewell'), ('main.nra', 4, 37, 'farewell'),
                          ('words.nra', 3, 15, 'farewell')])
        # `neura rename` refuses the same renames and changes nothing.
        for path, text in ((words, self.LISTED_WORDS), (main, source)):
            path.write_text(text)
        for file, place, name in (('main.nra', '1:19', 'top'), ('main.nra', '5:20', 'tmp'), ('words.nra', '4:16', 'top')):
            with self.subTest(file=file, name=name):
                result = subprocess.run([BINARY, 'rename', file, place, name], capture_output=True, text=True,
                                        cwd=self.root)
                self.assertEqual(result.returncode, 1, result.stderr)
                self.assertIn('would change what the name at', result.stderr)
                self.assertEqual(words.read_text(), self.LISTED_WORDS)
                self.assertEqual(main.read_text(), source)

    def test_rename_is_refused_when_a_type_or_an_unedited_file_would_change(self):
        # An alias renamed to a type the file declares would make `c: Hue`
        # name that type; an export renamed to a name another module of an
        # `import *` gives would make a file the rename does not edit stop
        # compiling.
        files = {'shapes.nra': 'let Shapes = module (\n    export const Colour = enum (Red, Green, Blue);\n);\n',
                 'user.nra': ('import { Colour as Hue } from Shapes;\nconst Tint = enum (Red, Green, Blue);\n'
                              'const f = func(c: Hue) -> int => 1;\n'),
                 'words.nra': 'let Words = module (\n    export let hello = func() -> int => 1;\n);\n',
                 'other.nra': 'let Other = module (\n    export let hi = func() -> int => 2;\n);\n',
                 'star.nra': 'import * from Words;\nimport * from Other;\nconst g = func() -> int => hi();\n'}
        for name, text in files.items():
            (self.root / name).write_text(text)
        for name in ('shapes.nra', 'user.nra', 'words.nra'):
            self.client.open(self.root / name, files[name])
        user, words = self.root / 'user.nra', self.root / 'words.nra'
        for line in (0, 2):
            self.assertIn("would change what the name at", self.rename_refusal(user, files['user.nra'], line, 'Hue', 'Tint'))
        self.assertIn("ambiguous promoted name 'hi'", self.rename_refusal(words, files['words.nra'], 1, 'hello', 'hi'))
        for file, place, name, reason in (('user.nra', '1:20', 'Tint', 'would change what the name at'),
                                          ('words.nra', '2:16', 'hi', "ambiguous promoted name 'hi'")):
            with self.subTest(file=file):
                result = subprocess.run([BINARY, 'rename', file, place, name], capture_output=True, text=True,
                                        cwd=self.root)
                self.assertEqual(result.returncode, 1, result.stderr)
                self.assertIn(reason, result.stderr)
        for name, text in files.items():
            self.assertEqual((self.root / name).read_text(), text)

    def test_rename_to_a_built_in_type_name_is_refused_with_the_reason(self):
        # A class or a type parameter renamed to a built-in type name would
        # be E0589 (Types.md, Built-in type names): the rename is refused and
        # says why. A function may take such a name.
        path = self.root / 'box.nra'
        source = ('let Box = class<T> (\n'
                  '    export let length: int = 42;\n'
                  ');\n'
                  'const size = func(b: Box<int>) -> int => b.length;\n'
                  'const other = func<E>(n: E) -> E => n;\n')
        self.client.open(path, source)
        self.assertEqual(self.published(path), [])
        for line, word, name in ((0, 'Box', 'List'), (0, 'Box', 'string'), (3, 'Box', 'int32'), (4, 'E', 'byte')):
            with self.subTest(word=word, name=name):
                message = self.rename_refusal(path, source, line, word, name)
                self.assertIn("'%s' is a built-in type name" % name, message)
        self.assertEqual(self.rename_edits(path, source, 4, 'other', 'List'), [('box.nra', 4, 6, 'List')])
        path.write_text(source)
        result = subprocess.run([BINARY, 'rename', 'box.nra', '1:5', 'List'], capture_output=True, text=True,
                                cwd=self.root)
        self.assertEqual(result.returncode, 1, result.stderr)
        self.assertIn("'List' is a built-in type name", result.stderr)
        self.assertEqual(path.read_text(), source)

    def test_a_library_inside_the_workspace_is_not_workspace_source(self):
        # The standard library inside the workspace, as in the repository,
        # and outside it: user renames edit only user files, nothing of the
        # library is renamed, and references, definition and hover resolve
        # inside the library and from user files into it.
        outside = pathlib.Path(tempfile.mkdtemp(prefix='neura-lsp-library-'))
        try:
            for layout, library in (('inside', self.root / 'stdlib'), ('outside', outside / 'stdlib')):
                with self.subTest(layout=layout):
                    self.check_library_layout(library)
        finally:
            shutil.rmtree(outside, ignore_errors=True)

    def check_library_layout(self, library):
        shutil.copytree(REPOSITORY / 'stdlib', library)
        client = Client(self.root, stdlib=library)
        try:
            path = self.root / 'm.nra'
            source = ('import { print_line, print as say } from Std.Io.Console;\n'
                      'import { Duration as D, of_seconds } from Std.Time.Duration;\n'
                      'const f = func(d: D) -> D => of_seconds(1);\n'
                      'const g = func() { print_line("x"); say("y"); };\n')
            client.open(path, source)
            self.assertEqual(self.rename_edits(path, source, 2, 'D', 'Span', client=client),
                             [('m.nra', 1, 21, 'Span'), ('m.nra', 2, 18, 'Span'), ('m.nra', 2, 24, 'Span')])
            self.assertEqual(self.rename_edits(path, source, 3, 'say', 'emit', client=client),
                             [('m.nra', 0, 30, 'emit'), ('m.nra', 3, 36, 'emit')])
            for line, word in ((0, 'print_line'), (1, 'Duration'), (2, 'of_seconds')):
                with self.subTest(word=word):
                    with self.assertRaises(AssertionError) as raised:
                        self.rename_edits(path, source, line, word, 'zz', client=client)
                    self.assertIn(f"'{word}' is declared in the standard library, which a rename does not edit",
                                  str(raised.exception))
            # A library function's references inside the library: the
            # declaration of `append_bytes` in strings.nra and its eight uses.
            strings = library / 'std/text/strings.nra'
            text = strings.read_text()
            client.open(strings, text)
            lines = text.split('\n')
            declared = next(i for i, line in enumerate(lines) if 'let append_bytes = func' in line)
            uses = [i for i, line in enumerate(lines) if re.search(r'\bappend_bytes\(bytes', line)]
            self.assertEqual(len(uses), 8)
            column = lines[declared].index('append_bytes')
            found = client.request('textDocument/references', {**params(strings, declared, column),
                                                                'context': {'includeDeclaration': True}})
            self.assertEqual(sorted((pathlib.Path(item['uri']).name, item['range']['start']['line']) for item in found),
                             sorted([('strings.nra', declared)] + [('strings.nra', i) for i in uses]))
            definition = client.request('textDocument/definition',
                                        params(strings, uses[0], lines[uses[0]].index('append_bytes')))
            definition = definition[0] if isinstance(definition, list) else definition
            self.assertEqual((pathlib.Path(definition['uri']).name, definition['range']['start']['line']),
                             ('strings.nra', declared))
            hover = client.request('textDocument/hover', params(strings, uses[0], lines[uses[0]].index('append_bytes')))
            self.assertIn('append_bytes', json.dumps(hover))
            # Nothing of the library is renamed, a local of one of its files
            # included, with the same answer.
            local = next(i for i, line in enumerate(lines) if line.strip() == 'let k = 0;')
            for line, word in ((declared, 'append_bytes'), (local, 'k')):
                with self.assertRaises(AssertionError) as raised:
                    client.request('textDocument/rename', {**params(strings, line, lines[line].index(word)),
                                                           'newName': 'renamed'})
                self.assertIn(f"'{word}' is declared in the standard library, which a rename does not edit",
                              str(raised.exception))
            # From a user file into the library: an export's references
            # include its declaration and its uses in library files.
            found = client.request('textDocument/references', {**params(path, 1, source.split('\n')[1].index('of_seconds')),
                                                               'context': {'includeDeclaration': True}})
            files = {pathlib.Path(item['uri']).name for item in found}
            self.assertLessEqual({'m.nra', 'duration.nra'}, files)
            self.assertTrue(files - {'m.nra', 'duration.nra'}, files)
            definition = client.request('textDocument/definition',
                                        params(path, 2, source.split('\n')[2].index('of_seconds')))
            definition = definition[0] if isinstance(definition, list) else definition
            self.assertEqual(pathlib.Path(definition['uri']).name, 'duration.nra')
        finally:
            client.close()
            # The next layout's workspace holds no copy of the library.
            shutil.rmtree(library, ignore_errors=True)

    def test_record_field_rename_pins_each_derived_wire_name(self):
        path = self.root / 'model.nra'
        source = ('import Std.Encoding.Json as json;\n'
                  'const User = record (name: string);\n'
                  'let A = derive json.Codec<User>;\n'
                  'let B = derive json.Codec<User> { field User.name: "nickname"; };\n'
                  'import Std.Io.Console as console;\n'
                  'import Std.Program as program;\n'
                  'import * from Std.Core.Result;\n'
                  'let App = module:program.Entry (\n'
                  '    export let main = func(args: string[]) -> program.ExitCode {\n'
                  '        last user = User("Ada");\n'
                  '        match (A.encode(user)) { Result.Ok(text) => { console.print_line(text); }, '
                  'Result.Err(_) => { return program.ExitCode.Failure; }, }\n'
                  '        match (B.encode(user)) { Result.Ok(text) => { console.print_line(text); }, '
                  'Result.Err(_) => { return program.ExitCode.Failure; }, }\n'
                  '        return program.ExitCode.Ok;\n'
                  '    };\n'
                  ');\n')
        self.client.open(path, source)
        response = self.client.request('textDocument/rename', {**params(path, 1, 23), 'newName': 'display'})
        edits = response['documentChanges'][0]['edits']
        pinned = [edit for edit in edits if edit.get('annotationId') == 'neura.preserveSchema']
        self.assertEqual(len(pinned), 1)
        self.assertIn('field User.display: "name";', pinned[0]['newText'])
        lines = source.splitlines(keepends=True)
        for edit in sorted(edits, key=lambda e: (e['range']['start']['line'], e['range']['start']['character']),
                           reverse=True):
            start, end = edit['range']['start'], edit['range']['end']
            self.assertEqual(start['line'], end['line'])
            line = lines[start['line']]
            lines[start['line']] = line[:start['character']] + edit['newText'] + line[end['character']:]
        self.assertIn('record (display: string)', lines[1])
        self.assertIn('field User.display: "nickname";', lines[3])
        self.assertTrue(response['changeAnnotations']['neura.preserveSchema']['label'])
        for snapshot in (source, ''.join(lines)):
            path.write_text(snapshot)
            image = self.root / 'rename.nvr'
            subprocess.run([BINARY, 'build', path, '-o', image], check=True, capture_output=True)
            program = subprocess.run([BINARY, 'run', image], check=True, text=True, capture_output=True)
            self.assertEqual(program.stdout, '{"name":"Ada"}\n{"nickname":"Ada"}\n')

    def test_variant_rename_pins_its_wire_name(self):
        # docs/design/Records030.md, Tooling: a renamed variant reachable from
        # an unpinned derivation keeps its wire name through a new mapping.
        path = self.root / 'modes.nra'
        source = ('import Std.Encoding.Json as json;\n'
                  'const Mode = enum (Fast, Slow);\n'
                  'let ModeJson = derive json.Codec<Mode>;\n'
                  'const pick = func() -> Mode => Mode.Fast;\n')
        self.client.open(path, source)
        response = self.client.request('textDocument/rename', {**params(path, 1, 19), 'newName': 'Quick'})
        edits = response['documentChanges'][0]['edits']
        pinned = [edit['newText'] for edit in edits if edit.get('annotationId') == 'neura.preserveSchema']
        self.assertEqual(len(pinned), 1)
        self.assertIn('variant Mode.Quick: "Fast";', pinned[0])
        self.assertEqual(sorted(edit['newText'] for edit in edits if 'annotationId' not in edit), ['Quick', 'Quick'])

    def test_payload_field_rename_reaches_patterns_constructors_and_pins(self):
        # docs/design/Records030.md, Tooling: a named payload field renames
        # with its constructor labels, braced patterns and mapping paths, a
        # field of the same name in another variant stays, and an unpinned
        # derivation keeps the old wire name.
        path = self.root / 'payload.nra'
        source = ('import Std.Io.Console as console;\n'
                  'import Std.Encoding.Json as json;\n'
                  'import Std.Program as program;\n'
                  'import * from Std.Core.Result;\n'
                  'const Mode = enum (Fast, Slow { speed: int, limit: int }, Odd { speed: int });\n'
                  'let ModeJson = derive json.Codec<Mode>;\n'
                  'let Other = derive json.Codec<Mode> { field Mode.Slow.speed: "pace"; };\n'
                  'const describe = func(mode: Mode) -> int {\n'
                  '    return match (mode) {\n'
                  '        Mode.Slow { speed: s, limit: l } => s + l,\n'
                  '        Mode.Odd { speed: s } => s,\n'
                  '        _ => 0,\n'
                  '    };\n'
                  '};\n'
                  'let App = module:program.Entry (\n'
                  '    export let main = func(args: string[]) -> program.ExitCode {\n'
                  '        let slow = Mode.Slow { speed: 3, limit: 4 };\n'
                  '        console.print_line((describe(slow) + describe(Mode.Odd { speed: 9 })).to_string());\n'
                  '        match (ModeJson.encode(slow)) { Result.Ok(text) => { console.print_line(text); }, '
                  'Result.Err(_) => {}, }\n'
                  '        match (Other.encode(slow)) { Result.Ok(text) => { console.print_line(text); }, '
                  'Result.Err(_) => {}, }\n'
                  '        return program.ExitCode.Ok;\n'
                  '    };\n'
                  ');\n')
        self.client.open(path, source)
        slow_speed = [(4, 32), (6, 54), (9, 20), (16, 31)]
        for line, character in slow_speed:
            with self.subTest(at=(line, character)):
                rename = self.client.request('textDocument/rename',
                                             {**params(path, line, character), 'newName': 'rate'})
                edits = rename['documentChanges'][0]['edits']
                plain = sorted((edit['range']['start']['line'], edit['range']['start']['character'])
                               for edit in edits if 'annotationId' not in edit)
                self.assertEqual(plain, slow_speed)
                pinned = [edit['newText'] for edit in edits if edit.get('annotationId') == 'neura.preserveSchema']
                self.assertEqual(len(pinned), 1)
                self.assertIn('field Mode.Slow.rate: "speed";', pinned[0])
        lines = source.splitlines(keepends=True)
        for edit in sorted(edits, key=lambda e: (e['range']['start']['line'], e['range']['start']['character']),
                           reverse=True):
            start, end = edit['range']['start'], edit['range']['end']
            line = lines[start['line']]
            lines[start['line']] = line[:start['character']] + edit['newText'] + line[end['character']:]
        renamed = ''.join(lines)
        self.assertIn('Odd { speed: int }', renamed)
        self.assertIn('Mode.Odd { speed: s }', renamed)
        for snapshot in (source, renamed):
            path.write_text(snapshot)
            image = self.root / 'payload.nvr'
            subprocess.run([BINARY, 'build', path, '-o', image], check=True, capture_output=True)
            program = subprocess.run([BINARY, 'run', image], check=True, text=True, capture_output=True)
            self.assertEqual(program.stdout, '16\n{"variant":"Slow","payload":{"speed":3,"limit":4}}\n'
                                             '{"variant":"Slow","payload":{"pace":3,"limit":4}}\n')

    def test_record_field_rename_reaches_labels_and_copies(self):
        # docs/design/Records030.md, Tooling: the component, the constructor's
        # label, a copy's replacement name and a use rename together.
        path = self.root / 'users.nra'
        source = ('const User = record (id: int, name: string);\n'
                  'const make = func() -> User => User(id: 1, name: "a");\n'
                  'const copy = func(u: User) -> User => with(u) { name: u.name };\n')
        self.client.open(path, source)
        definition = self.client.request('textDocument/definition', params(path, 2, 49))
        self.assertEqual(definition['range']['start'], {'line': 0, 'character': 30})
        rename = self.client.request('textDocument/rename', {**params(path, 0, 31), 'newName': 'label'})
        starts = sorted((edit['range']['start']['line'], edit['range']['start']['character'])
                        for item in rename['documentChanges'] for edit in item['edits'])
        self.assertEqual(starts, [(0, 30), (1, 43), (2, 48), (2, 56)])

    def test_record_hover_and_copy_completion(self):
        # Hover lists a record's generated members; completion in a copy's
        # braces offers the fields not yet replaced, also in an unfinished
        # copy at the end of the buffer (edge case 57).
        path = self.root / 'records.nra'
        self.client.open(path, 'const User = record (id: int, name: string);\n'
                               'const copy = func(u: User) -> User => with(u) { id: 2, };\n')
        hover = self.client.request('textDocument/hover', params(path, 0, 7))['contents']['value']
        self.assertIn('record User (id: int, name: string)', hover)
        self.assertIn('export let init = func(id: int, name: string);', hover)
        self.assertIn('export let hash_code = func() -> uint32;', hover)
        items = self.client.request('textDocument/completion', params(path, 1, 55))['items']
        self.assertEqual([item['label'] for item in items], ['name:'])
        unfinished = self.root / 'unfinished.nra'
        self.client.open(unfinished, 'const User = record (id: int, name: string);\n'
                                     'const copy = func(u: User) -> User => with(u) {')
        items = self.client.request('textDocument/completion', params(unfinished, 1, 48))['items']
        self.assertEqual([item['label'] for item in items], ['id:', 'name:'])
        reports = [n['params']['diagnostics'] for n in self.client.notifications
                   if n['method'] == 'textDocument/publishDiagnostics' and n['params']['uri'] == unfinished.as_uri()]
        self.assertEqual([item['code'] for item in reports[-1]], ['E0203'])

    RECORD_POSITIONS = (
        'const P = record (let x: int, y: int) (\n'
        '    export mut const bump = func(dx: int) { x += dx; };\n'
        ');\n'
        'const make = func() -> P => P(x: 1, y: 2);\n'
        'const read = func(p: P) -> int => p.x;\n'
        'const copy = func(p: P) -> P => with(p) { x: 5 };\n'
        'const use = func() {\n'
        '    let p = P(1, 2);\n'
        '    p.bump(3);\n'
        '};\n')

    def test_record_hover_definition_and_rename_in_every_position(self):
        # A record's name, a component in the header, in a construction label, in
        # `p.x`, in the label of a copy and in a `mut` method, and the `mut`
        # method at its declaration and its call, resolve to one declaration.
        path = self.root / 'positions.nra'
        self.client.open(path, self.RECORD_POSITIONS)
        lines = self.RECORD_POSITIONS.split('\n')
        def at(line, needle, shift=0):
            return line, lines[line].index(needle) + shift
        component = {'line': 0, 'character': 22}
        for name, position, declaration, hover in (
                ('record name in a type', at(3, 'P', 0), {'line': 0, 'character': 6}, 'record P (x: int, y: int)'),
                ('record name in a construction', at(7, 'P'), {'line': 0, 'character': 6}, 'record P (x: int, y: int)'),
                ('component in the header', at(0, 'x'), component, 'x: int'),
                ('label of a construction', at(3, 'x: 1'), component, 'x: int'),
                ('component read', at(4, 'p.x', 2), component, 'x: int'),
                ('label of a copy', at(5, 'x: 5'), component, 'x: int'),
                ('component in a mut method', at(1, 'x +='), component, 'x: int'),
                ('mut method at its declaration', at(1, 'bump'), {'line': 1, 'character': 21}, 'mut bump(dx: int'),
                ('mut method at its call', at(8, 'bump'), {'line': 1, 'character': 21}, 'mut bump(dx: int')):
            with self.subTest(name):
                definition = self.client.request('textDocument/definition', params(path, *position))
                definition = definition[0] if isinstance(definition, list) else definition
                self.assertEqual(definition['range']['start'], declaration)
                value = self.client.request('textDocument/hover', params(path, *position))['contents']['value']
                self.assertIn(hover, value)
        def renamed(position):
            rename = self.client.request('textDocument/rename', {**params(path, *position), 'newName': 'moved'})
            return sorted((edit['range']['start']['line'], edit['range']['start']['character'])
                          for change in rename['documentChanges'] for edit in change['edits'])
        for position in (at(0, 'x'), at(3, 'x: 1'), at(4, 'p.x', 2), at(5, 'x: 5'), at(1, 'x +=')):
            self.assertEqual(renamed(position), [(0, 22), (1, 44), (3, 30), (4, 36), (5, 42)])
        for position in (at(1, 'bump'), at(8, 'bump')):
            self.assertEqual(renamed(position), [(1, 21), (8, 6)])
        for position in (at(0, 'P'), at(3, 'P'), at(7, 'P')):
            self.assertEqual(renamed(position), [(0, 6), (3, 23), (3, 28), (4, 21), (5, 21), (5, 27), (7, 12)])

    def test_copy_completion_of_a_generic_record_held_by_an_inferred_local(self):
        # The record's name comes from the checked type, `Box`, and not from the
        # spelling `Box<int32>` of the local's type.
        path = self.root / 'generic.nra'
        source = ('const Box = record<T> (item: T, count: int);\n'
                  'const use = func() -> int {\n'
                  '    let b = Box<int>(1, 2);\n'
                  '    const q = with(b) { item: 5, };\n'
                  '    return b.count;\n'
                  '};\n')
        self.client.open(path, source)
        items = self.client.request('textDocument/completion', params(path, 3, source.split('\n')[3].index('item: 5, ') + 9))['items']
        self.assertEqual([item['label'] for item in items], ['count:'])

    def test_unfinished_record_call_declares_nothing(self):
        # Edge case 142: `record (id` is an expression by the lookahead.
        path = self.root / 'partial.nra'
        self.client.open(path, 'let other = 1;\nconst P = record (id')
        response = self.client.request('textDocument/documentSymbol', {'textDocument': {'uri': path.as_uri()}})
        self.assertEqual([symbol['name'] for symbol in response], ['other'])
        reports = [n['params']['diagnostics'] for n in self.client.notifications
                   if n['method'] == 'textDocument/publishDiagnostics' and n['params']['uri'] == path.as_uri()]
        self.assertEqual([item['code'] for item in reports[-1]], ['E0203'])

    def test_partial_record_at_the_end_keeps_its_components(self):
        # Edge case 141: one E0203, and the recovering parser keeps `P` with
        # the component read so far, so the outline and hover know it.
        path = self.root / 'partial-record.nra'
        self.client.open(path, 'let other = 1;\nconst P = record (id: int64,')
        response = self.client.request('textDocument/documentSymbol', {'textDocument': {'uri': path.as_uri()}})
        self.assertEqual([symbol['name'] for symbol in response], ['other', 'P'])
        hover = self.client.request('textDocument/hover', params(path, 1, 6))['contents']['value']
        self.assertIn('record P (id: int64)', hover)
        self.assertIn('export let init = func(id: int64);', hover)
        reports = [n['params']['diagnostics'] for n in self.client.notifications
                   if n['method'] == 'textDocument/publishDiagnostics' and n['params']['uri'] == path.as_uri()]
        self.assertEqual([item['code'] for item in reports[-1]], ['E0203'])
        path.write_text('let other = 1;\nconst P = record (id: int64,')
        result = subprocess.run([BINARY, 'check', path], capture_output=True, text=True)
        self.assertEqual(result.stderr.count('error['), 1, result.stderr)
        self.assertIn('E0203', result.stderr)

    def test_unfinished_property_clause_keeps_the_interface(self):
        # Edge case 143: one E0202; the interface keeps its other members,
        # and completion after the '|' offers the bodyless clauses.
        path = self.root / 'partial-interface.nra'
        self.client.open(path, 'let before = 1;\nlet Named = interface (\n    let other = func() -> int;\n'
                               '    let name: string;\n        |')
        response = self.client.request('textDocument/documentSymbol', {'textDocument': {'uri': path.as_uri()}})
        self.assertEqual([symbol['name'] for symbol in response], ['before', 'Named'])
        self.assertIn('other', [child['name'] for child in response[1].get('children', [])])
        items = self.client.request('textDocument/completion', params(path, 4, 9))['items']
        self.assertEqual([item['label'] for item in items], ['get;', 'set;'])
        reports = [n['params']['diagnostics'] for n in self.client.notifications
                   if n['method'] == 'textDocument/publishDiagnostics' and n['params']['uri'] == path.as_uri()]
        self.assertEqual([item['code'] for item in reports[-1]], ['E0202'])
        # In a class the same '|' still offers the clause words of a hook or
        # accessor.
        other = self.root / 'partial-class.nra'
        self.client.open(other, 'let Box = class (\n    export let label: string = "";\n        |')
        items = self.client.request('textDocument/completion', params(other, 2, 9))['items']
        self.assertEqual([item['label'] for item in items], ['get', 'set', 'virtual', 'override'])

    def test_unfinished_member_inside_a_module(self):
        # Edge cases 141 and 143 one level down: the module around the
        # unfinished record or interface keeps it, with one error.
        for name, source, code, path_names in (
                ('nested-record.nra', 'let before = 1;\nlet M = module (\n    export const P = record (id: int64,',
                 'E0203', ['M', 'P']),
                ('nested-interface.nra', 'let before = 1;\nlet M = module (\n    export let Named = interface (\n'
                 '        let other = func() -> int;\n        let name: string;\n            |', 'E0202',
                 ['M', 'Named', 'other'])):
            with self.subTest(name=name):
                path = self.root / name
                self.client.open(path, source)
                symbols = self.client.request('textDocument/documentSymbol',
                                              {'textDocument': {'uri': path.as_uri()}})
                self.assertEqual([symbol['name'] for symbol in symbols], ['before', 'M'])
                found, level = [], symbols[1]
                while level is not None:
                    found.append(level['name'])
                    children = [child for child in level.get('children', []) if child['name'] in path_names]
                    level = children[0] if children else None
                self.assertEqual(found, path_names)
                reports = [n['params']['diagnostics'] for n in self.client.notifications
                           if n['method'] == 'textDocument/publishDiagnostics' and n['params']['uri'] == path.as_uri()]
                self.assertEqual([item['code'] for item in reports[-1]], [code])

    def test_property_rename_reaches_requirement_fields_and_overrides(self):
        # docs/design/Records030.md, Tooling: a property is one name across
        # its interface requirement, the field that satisfies it, the
        # `override let` of that field and every use, from any of them.
        path = self.root / 'property.nra'
        source = ('let Named = interface (\n'
                  '    let name: string;\n'
                  '        | get;\n'
                  ');\n'
                  'let Shape = class implements Named (\n'
                  '    export let name: string = "shape";\n'
                  '        | virtual get: name;\n'
                  ');\n'
                  'let Circle = class: Shape (\n'
                  '    export override let name: string;\n'
                  '        | override get: "circle of " + name;\n'
                  ');\n'
                  'const read = func(n: Named) -> string => n.name;\n')
        self.client.open(path, source)
        places = [(1, 8), (5, 15), (6, 23), (9, 24), (10, 39), (12, 43)]
        for line, character in places:
            with self.subTest(at=(line, character)):
                rename = self.client.request('textDocument/rename',
                                             {**params(path, line, character), 'newName': 'title'})
                edits = [edit for item in rename['documentChanges'] for edit in item['edits']]
                self.assertEqual(sorted((edit['range']['start']['line'], edit['range']['start']['character'])
                                        for edit in edits), places)
                self.assertTrue(all(edit['newText'] == 'title' for edit in edits))
        # Go to definition on the override and in its body reaches the field.
        for line, character in ((9, 24), (10, 39)):
            definition = self.client.request('textDocument/definition', params(path, line, character))
            self.assertEqual(definition['range']['start'], {'line': 5, 'character': 15})
        renamed = source.replace('name', 'title')
        path.write_text(renamed)
        result = subprocess.run([BINARY, 'check', path], capture_output=True, text=True)
        self.assertEqual(result.returncode, 0, result.stderr)

    def test_method_rename_reaches_requirement_and_implementations(self):
        # docs/lang/Polymorphism.md, Interfaces: a member that implements a
        # requirement is bound to it without `override`, so the method is one
        # name across the requirement, every implementation and every call.
        path = self.root / 'implemented.nra'
        source = ('let Shape = interface (\n'
                  '    let area = func() -> int;\n'
                  ');\n'
                  'let Square = class implements Shape (\n'
                  '    export let area = func() -> int => 4;\n'
                  ');\n'
                  'let Circle = class implements Shape (\n'
                  '    export let area = func() -> int => 3;\n'
                  ');\n'
                  'const read = func(s: Shape) -> int => s.area();\n')
        self.client.open(path, source)
        places = [(1, 8), (4, 15), (7, 15), (9, 40)]
        for line, character in places:
            with self.subTest(at=(line, character)):
                rename = self.client.request('textDocument/rename',
                                             {**params(path, line, character), 'newName': 'size'})
                edits = [edit for item in rename['documentChanges'] for edit in item['edits']]
                self.assertEqual(sorted((edit['range']['start']['line'], edit['range']['start']['character'])
                                        for edit in edits), places)
        # Go to implementation on the requirement lists both members.
        implementations = self.client.request('textDocument/implementation', params(path, 1, 8))
        self.assertEqual(sorted(item['range']['start']['line'] for item in implementations), [4, 7])
        path.write_text(source.replace('area', 'size'))
        result = subprocess.run([BINARY, 'check', path], capture_output=True, text=True)
        self.assertEqual(result.returncode, 0, result.stderr)
        # An implementation of a library interface's method keeps its name:
        # renaming it alone would end the conformance.
        library = self.root / 'closed.nra'
        self.client.open(library,
                         'import Std.Io.Closeable as closeable;\n'
                         'import Std.Core.Result as result;\n'
                         'import Std.Core.Unit as unit;\n'
                         'let Door = class implements closeable.Closeable (\n'
                         '    export let close = func() -> result.Result<unit.Unit> =>'
                         ' result.Result<unit.Unit>.Ok(unit.Unit.Value);\n'
                         ');\n')
        with self.assertRaises(AssertionError) as refused:
            self.client.request('textDocument/rename', {**params(library, 4, 15), 'newName': 'shut'})
        self.assertIn("'close' implements a requirement of Closeable from the standard library",
                      str(refused.exception))

    def test_conversion_sites_reach_their_convert(self):
        # docs/lang/Types.md, Conversions: `value as T` calls the `convert`
        # alternative of the conformance it uses, so hover, definition and
        # references treat its `as` as a use of that `convert`; a rename of
        # `convert` is refused, since Convertible<T> fixes its name.
        path = self.root / 'converted.nra'
        source = ('import { Convertible } from Std.Core.Convertible;\n'
                  'let Meters = class implements Convertible<int64>, Convertible<string> (\n'
                  '    export let convert = func() -> int64 => 3\n'
                  '        or func() -> string => "three";\n'
                  ');\n'
                  'const number = func(m: Meters) -> int64 => m as int64;\n'
                  'const text = func(m: Meters) -> string => (m as string) + "!";\n')
        self.client.open(path, source)
        self.assertEqual(self.published(path), [])
        number, text = self.at(source, 5, 'as'), self.at(source, 6, 'as')
        hover = self.client.request('textDocument/hover', params(path, *number))
        self.assertIn('convert', hover['contents']['value'])
        # Each `as` goes to the alternative it calls; the alternatives are
        # one overload group, whose references hold every `as` site.
        for site, line in ((number, 2), (text, 3)):
            definition = self.client.request('textDocument/definition', params(path, *site))
            self.assertEqual((definition['uri'], definition['range']['start']['line']), (path.as_uri(), line))
        for site in (number, text, self.at(source, 2, 'convert')):
            found = self.client.request('textDocument/references', {
                **params(path, *site), 'context': {'includeDeclaration': False}})
            self.assertEqual(sorted((item['range']['start']['line'], item['range']['start']['character'])
                                    for item in found), [number, text])
        tokens = self.client.request('textDocument/semanticTokens/full', params(path))['data']
        line = column = 0
        kinds = {}
        for index in range(0, len(tokens), 5):
            line += tokens[index]
            column = tokens[index + 1] if tokens[index] else column + tokens[index + 1]
            kinds[(line, column)] = tokens[index + 3]
        self.assertEqual(kinds.get(number), 14)
        refusal = self.rename_refusal(path, source, 2, 'convert', 'to_value')
        self.assertIn("'convert' implements a requirement of Convertible from the standard library", refusal)
        refusal = self.rename_refusal(path, source, 5, 'as', 'to_value')
        self.assertIn("implements a requirement of Convertible", refusal)

    def test_record_completion_paths(self):
        # docs/design/Records030.md, Language server: `override let` offers
        # the base's virtual properties, `T.` the static requirements of T's
        # bounds, and a derivation's mapping paths the fields, variants and
        # named payload fields of the shapes.
        path = self.root / 'paths.nra'
        cases = [
            ('let Shape = class (\n    export let label: string = "s";\n        | virtual get: label;\n'
             '    export let plain: int = 1;\n);\nlet Circle = class: Shape (\n    export override let ',
             '\n);\n', {'label'}, {'plain'}),
            ('let Shape = class (\n    export let label: string = "s";\n        | virtual get: label;\n'
             '    export let plain: int = 1;\n);\nlet Circle = class: Shape (\n    export override let ',
             '\n);\n', {'label'}, {'plain'}),
            ('let Additive = interface<T> (\n    static const zero = func() -> T;\n'
             '    static const add = func(a: T, b: T) -> T;\n    let other = func() -> int;\n);\n'
             'const sum = func<T: Additive<T>>(items: T[]) -> T {\n    let total = T.',
             '\n};\n', {'zero', 'add'}, {'other'}),
            ('import Std.Encoding.Json as json;\nconst User = record (id: int, name: string);\n'
             'let UserJson = derive json.Codec<User> {\n    field User.', '\n};\n', {'id', 'name'}, set()),
            ('import Std.Encoding.Json as json;\nconst Mode = enum (Fast, Slow { speed: int }, Odd(int));\n'
             'let ModeJson = derive json.Codec<Mode> {\n    variant Mode.', '\n};\n', {'Fast', 'Slow', 'Odd'},
             set()),
            ('import Std.Encoding.Json as json;\nconst Mode = enum (Fast, Slow { speed: int }, Odd(int));\n'
             'let ModeJson = derive json.Codec<Mode> {\n    field Mode.', '\n};\n', {'Slow'}, {'Fast', 'Odd'}),
            ('import Std.Encoding.Json as json;\nconst Mode = enum (Fast, Slow { speed: int }, Odd(int));\n'
             'let ModeJson = derive json.Codec<Mode> {\n    field Mode.Slow.', '\n};\n', {'speed'}, set()),
        ]
        for source, closing, expected, absent in cases:
            with self.subTest(source=source.splitlines()[-1]):
                self.client.open(path, source + closing)
                line = source.count('\n')
                character = len(source.rsplit('\n', 1)[-1])
                labels = {item['label'] for item in
                          self.client.request('textDocument/completion', params(path, line, character))['items']}
                self.assertTrue(expected <= labels, labels)
                self.assertFalse(absent & labels, labels)

    def test_generator_and_using_bindings_in_the_editor(self):
        # docs/design/Lifetime030.md, Tooling: hover, rename, signature help
        # and the outline treat a generator as the function it is written
        # as, and a `using` binding as a local; the generated state class
        # and its members are not shown.
        path = self.root / 'lifetime.nra'
        source = ('import Std.Io.Console as console;\n'
                  'import Std.Io.Closeable as closeable;\n'
                  'import * from Std.Core.Result;\n'
                  'import * from Std.Core.Unit;\n'
                  'let Resource = class implements closeable.Closeable (\n'
                  '    export let close = func -> Result<Unit> => Result<Unit>.Ok(Unit.Value);\n'
                  ');\n'
                  'const squares = iterator(count: int) -> int {\n'
                  '    for (let index = 0; index < count; index++) {\n'
                  '        let square = index * index;\n'
                  '        yield square;\n'
                  '    }\n'
                  '};\n'
                  'const used = func() -> Result<int> {\n'
                  '    using (const source = new Resource()) {\n'
                  '        let again = source;\n'
                  '    }\n'
                  '    return Result<int>.Ok(1);\n'
                  '};\n'
                  'const first = func() -> int => squares(3).iterator().next();\n')
        self.client.open(path, source)
        hover = lambda line, character: self.client.request('textDocument/hover',
                                                            params(path, line, character))['contents']['value']
        self.assertIn('squares(count: int32) -> Sequence<int32>', hover(7, 7))
        self.assertIn('squares(count: int32) -> Sequence<int32>', hover(19, 32))
        self.assertIn('square: int32', hover(10, 15))
        self.assertIn('source: Resource', hover(14, 18))
        self.assertIn('source: Resource', hover(15, 22))
        for (line, character), expected in (((9, 13), [(9, 12), (10, 14)]), ((14, 18), [(14, 17), (15, 20)]),
                                            ((7, 7), [(7, 6), (19, 31)])):
            rename = self.client.request('textDocument/rename', {**params(path, line, character), 'newName': 'other'})
            self.assertEqual(sorted((edit['range']['start']['line'], edit['range']['start']['character'])
                                    for item in rename['documentChanges'] for edit in item['edits']), expected)
        signature = self.client.request('textDocument/signatureHelp', params(path, 19, 39))
        self.assertEqual(signature['signatures'][0]['label'], 'squares(count: int32) -> Sequence<int32>')
        symbols = self.client.request('textDocument/documentSymbol', {'textDocument': {'uri': path.as_uri()}})
        names = []
        def walk(items):
            for item in items:
                names.append(item['name'])
                walk(item.get('children', []))
        walk(symbols)
        self.assertIn('squares', names)
        self.assertIn('source', names)
        self.assertFalse({'has_next', 'next', 'init'} & set(names), names)
        self.assertFalse([name for name in names if name.startswith('$')], names)

    def test_command_line_rename(self):
        # docs/lang/Tooling.md, `neura rename`: the language server's rename
        # applied to the files on disk; it inserts the mapping that keeps a
        # derived wire name and says so, and refuses what the editor refuses.
        path = self.root / 'cli-model.nra'
        source = ('import Std.Encoding.Json as json;\n'
                  'const User = record (name: string);\n'
                  'let UserJson = derive json.Codec<User>;\n'
                  'const greet = func(u: User) -> string => u.name;\n')
        path.write_text(source)
        result = subprocess.run([BINARY, 'rename', path, '2:22', 'display'], capture_output=True, text=True,
                                cwd=self.root)
        self.assertEqual(result.returncode, 0, result.stderr)
        self.assertIn('field User.display: "name";', result.stderr)
        self.assertIn('so that the JSON wire name does not change', result.stderr)
        self.assertIn('applied 3 edits to 1 file', result.stderr)
        renamed = path.read_text()
        self.assertIn('const User = record (display: string);', renamed)
        self.assertIn('derive json.Codec<User> { field User.display: "name"; };', renamed)
        self.assertIn('=> u.display;', renamed)
        self.assertEqual(subprocess.run([BINARY, 'check', path], capture_output=True).returncode, 0)
        for arguments, message in ((['2:22', '9bad'], 'must be a Neura identifier'),
                                   (['1:1', 'other'], 'No resolved symbol'),
                                   (['9:1', 'other'], 'past the end'),
                                   (['2', 'other'], 'usage: neura rename')):
            with self.subTest(arguments=arguments):
                result = subprocess.run([BINARY, 'rename', path, *arguments], capture_output=True, text=True,
                                        cwd=self.root)
                self.assertEqual(result.returncode, 1)
                self.assertIn(message, result.stderr)
                self.assertEqual(path.read_text(), renamed)

    def test_command_line_rename_across_files_and_modules(self):
        # `neura rename` reads the files under the current directory, so a
        # caller in a subdirectory is renamed with the declaration, and a
        # module whose file follows its name moves with it, unless the new
        # file name is taken.
        project = self.root / 'project'
        (project / 'sub').mkdir(parents=True)
        (project / 'lib.nra').write_text('export let Lib = module (\n'
                                         '    export let plus = func(a: int, b: int) -> int => a + b;\n);\n')
        (project / 'app.nra').write_text('import Lib as lib;\nconst use = func() -> int => lib.plus(1, 2);\n')
        (project / 'sub' / 'more.nra').write_text('import Lib as lib;\n'
                                                  'const again = func() -> int => lib.plus(3, 4);\n')
        rename = lambda *arguments: subprocess.run([BINARY, 'rename', *arguments], capture_output=True, text=True,
                                                   cwd=project)
        result = rename('app.nra', '2:34', 'add')
        self.assertEqual(result.returncode, 0, result.stderr)
        self.assertIn('applied 3 edits to 3 files', result.stderr)
        self.assertIn('export let add = func', (project / 'lib.nra').read_text())
        self.assertIn('lib.add(1, 2)', (project / 'app.nra').read_text())
        self.assertIn('lib.add(3, 4)', (project / 'sub' / 'more.nra').read_text())
        result = rename('lib.nra', '1:12', 'Tools')
        self.assertEqual(result.returncode, 0, result.stderr)
        self.assertIn('moved', result.stderr)
        self.assertFalse((project / 'lib.nra').exists())
        self.assertIn('export let Tools = module', (project / 'tools.nra').read_text())
        self.assertIn('import Tools', (project / 'sub' / 'more.nra').read_text())
        for source in ('app.nra', 'sub/more.nra'):
            check = subprocess.run([BINARY, 'check', '-I', '.', source], capture_output=True, text=True, cwd=project)
            self.assertEqual(check.returncode, 0, check.stderr)
        (project / 'other.nra').write_text('let unrelated = 1;\n')
        before = {item: item.read_text() for item in project.rglob('*.nra')}
        result = rename('tools.nra', '1:12', 'Other')
        self.assertEqual(result.returncode, 1)
        self.assertIn('already exists', result.stderr)
        self.assertEqual({item: item.read_text() for item in project.rglob('*.nra')}, before)

    def test_incomplete_json_derivation_keeps_previous_symbols(self):
        path = self.root / 'model.nra'
        self.client.open(path, 'let visible = 1;\nlet Incomplete = derive')
        response = self.client.request('textDocument/documentSymbol', {'textDocument': {'uri': path.as_uri()}})
        self.assertIn('visible', [symbol['name'] for symbol in response])
        reports = [n['params']['diagnostics'] for n in self.client.notifications
                   if n['method'] == 'textDocument/publishDiagnostics' and n['params']['uri'] == path.as_uri()]
        self.assertEqual([item['code'] for item in reports[-1]], ['E0202'])

    def test_prepare_rename_uses_reference_range(self):
        module = self.root / 'math.nra'
        main = self.root / 'main.nra'
        self.client.open(module, 'let Math = module (export let add = func(a: int32, b: int32) -> int32 => a + b;);\n')
        self.client.open(main, 'import Math as math;\nconst compute = func -> int32 => math.add(2, 3);\n')
        prepared = self.client.request('textDocument/prepareRename', params(main, 1, 39))
        self.assertEqual(prepared['range'], {'start': {'line': 1, 'character': 38},
                                             'end': {'line': 1, 'character': 41}})
        self.assertEqual(prepared['placeholder'], 'add')

    def test_primitive_type_definition_is_absent_with_anonymous_closure(self):
        path = self.root / 'closures.nra'
        source = ('const make = func -> func(int32) -> int32 {\n'
                  ' return func(value: int32) -> int32 => value;\n'
                  '};\n'
                  'let count = 1;\n')
        self.client.open(path, source)
        self.assertIsNone(self.client.request('textDocument/typeDefinition', params(path, 3, 5)))

    def test_documentation_insertion_preserves_inline_declarations(self):
        path = self.root / 'inline.nra'
        source = 'let M = module ( export let f = func(value: int32) -> int32 => value; );\r\n'
        self.client.open(path, source)
        selected = source.index('f =')
        actions = self.client.request('textDocument/codeAction', {**params(path),
                    'range': {'start': {'line': 0, 'character': selected},
                              'end': {'line': 0, 'character': selected + 1}},
                    'context': {'diagnostics': [], 'only': ['refactor.rewrite']}})
        action = next(item for item in actions if item['title'] == 'Generate Neura documentation comment')
        updated = source
        for edit in reversed(action['edit']['documentChanges'][0]['edits']):
            begin = edit['range']['start']['character']
            end = edit['range']['end']['character']
            updated = updated[:begin] + edit['newText'] + updated[end:]
        self.assertNotIn('\n', updated.replace('\r\n', ''))
        for line in updated.splitlines():
            if line.strip().startswith('///'):
                self.assertNotIn('module', line)
        self.client.notify('textDocument/didChange', {'textDocument': {'uri': path.as_uri(), 'version': 2},
                           'contentChanges': [{'text': updated}]})
        self.client.request('textDocument/documentSymbol', params(path))
        diagnostics = [n['params']['diagnostics'] for n in self.client.notifications
                       if n.get('method') == 'textDocument/publishDiagnostics']
        self.assertEqual(diagnostics[-1], [])

    def test_code_action_edits_take_the_documents_line_ending(self):
        # The edits are ranges, so the bytes outside them are the client's;
        # their new text takes the document's first line ending (W08).
        inline = 'let M = module ( export let f = func(value: int32) -> int32 => value; );'
        for first, second, expected in (('\r\n', '\n', '\r\n'), ('\n', '\r\n', '\n')):
            path = self.root / ('mixed-' + expected.strip().encode().hex() + str(len(first)) + '.nra')
            source = inline + first + 'let next = 1;' + second
            self.client.open(path, source)
            selected = source.index('f =')
            actions = self.client.request('textDocument/codeAction', {**params(path),
                        'range': {'start': {'line': 0, 'character': selected},
                                  'end': {'line': 0, 'character': selected + 1}},
                        'context': {'diagnostics': [], 'only': ['refactor.rewrite']}})
            action = next(item for item in actions if item['title'] == 'Generate Neura documentation comment')
            edits = action['edit']['documentChanges'][0]['edits']
            self.assertTrue(edits)
            for edit in edits:
                self.assertEqual(edit['range']['start']['line'], 0)
                self.assertIn('\n', edit['newText'])
                self.assertEqual(edit['newText'].count('\n'), edit['newText'].count(expected))
                if expected == '\n':
                    self.assertNotIn('\r', edit['newText'])

    def test_utf16_crlf_diagnostic_and_versioned_edit(self):
        path = self.root / 'unicode.nra'
        source = 'let text = "😀"; let count = 1\r\nlet next = 2;\r\n'
        self.client.open(path, source)
        self.client.request('textDocument/documentSymbol', params(path))
        diagnostics = [n['params']['diagnostics'] for n in self.client.notifications
                       if n.get('method') == 'textDocument/publishDiagnostics'][-1]
        self.assertEqual(diagnostics[0]['range']['start'], {'line': 0, 'character': 30})
        actions = self.client.request('textDocument/codeAction', {**params(path),
                    'range': {'start': {'line': 0, 'character': 30}, 'end': {'line': 0, 'character': 30}},
                    'context': {'diagnostics': diagnostics}})
        self.assertTrue(actions)
        change = next(a for a in actions if a['kind'] == 'quickfix' and 'edit' in a)['edit']['documentChanges'][0]
        self.assertEqual(change['textDocument']['version'], 1)
        self.assertEqual(change['edits'][0]['newText'], ';')

    def test_crlf_document_is_analyzed_as_lf_and_edited_with_crlf(self):
        # W08: the document is read as the compiler reads the file, with CR LF
        # normalized to LF, and the edits sent back use its CR LF.
        path = self.root / 'crlf.nra'
        source = 'let first=1;\r\nlet second = first;\r\n'
        self.client.open(path, source)
        symbols = self.client.request('textDocument/documentSymbol', params(path))
        self.assertEqual(symbols[1]['selectionRange']['start'], {'line': 1, 'character': 4})
        edits = self.client.request('textDocument/formatting', {**params(path),
                                    'options': {'tabSize': 4, 'insertSpaces': True}})
        self.assertEqual(len(edits), 1)
        self.assertEqual(edits[0]['newText'], 'let first = 1;\r\nlet second = first;\r\n')
        self.assertEqual(edits[0]['range'], {'start': {'line': 0, 'character': 0},
                                             'end': {'line': 2, 'character': 0}})
        # Only the line endings differ from the formatted text: no edit.
        self.client.notify('textDocument/didChange', {'textDocument': {'uri': path.as_uri(), 'version': 2},
                           'contentChanges': [{'range': {'start': {'line': 0, 'character': 9},
                                                         'end': {'line': 0, 'character': 10}},
                                               'text': ' = '}]})
        self.assertEqual(self.client.request('textDocument/formatting', {**params(path),
                         'options': {'tabSize': 4, 'insertSpaces': True}}), [])
        # A change that inserts a CR LF line applies in the editor's text.
        self.client.notify('textDocument/didChange', {'textDocument': {'uri': path.as_uri(), 'version': 3},
                           'contentChanges': [{'range': {'start': {'line': 1, 'character': 0},
                                                         'end': {'line': 1, 'character': 0}},
                                               'text': 'let middle = 2;\r\n'}]})
        symbols = self.client.request('textDocument/documentSymbol', params(path))
        self.assertEqual([s['name'] for s in symbols], ['first', 'middle', 'second'])
        self.assertEqual(symbols[2]['selectionRange']['start'], {'line': 2, 'character': 4})
        diagnostics = [n['params']['diagnostics'] for n in self.client.notifications
                       if n.get('method') == 'textDocument/publishDiagnostics'
                       and n['params']['uri'] == path.as_uri()]
        self.assertEqual(diagnostics[-1], [])

    def test_edits_to_an_unopened_crlf_file_use_crlf(self):
        # A file the editor has not opened comes from the compiler's text,
        # whose CR LF is LF; the edits sent for it keep the file's CR LF.
        module = self.root / 'math.nra'
        main = self.root / 'main.nra'
        module.write_bytes(b'let Math = module (\r\n'
                           b'    export let add = func(a: int32, b: int32) -> int32 => a + b;\r\n'
                           b');\r\n')
        self.client.open(main, 'import Math as math;\nconst compute = func -> int32 => math.add(2, 3);\n')
        definition = self.client.request('textDocument/definition', params(main, 1, 38))
        self.assertEqual(definition['uri'], module.as_uri())
        actions = self.client.request('textDocument/codeAction', {**params(module),
                    'range': {'start': {'line': 1, 'character': 15}, 'end': {'line': 1, 'character': 16}},
                    'context': {'diagnostics': [], 'only': ['refactor.rewrite']}})
        action = next(item for item in actions if item['title'] == 'Generate Neura documentation comment')
        change = action['edit']['documentChanges'][0]
        self.assertEqual(change['textDocument']['uri'], module.as_uri())
        self.assertIsNone(change['textDocument']['version'])
        text = change['edits'][0]['newText']
        self.assertIn('/// @brief add.\r\n', text)
        self.assertNotIn('\n', text.replace('\r\n', ''))

    def test_command_line_rename_keeps_crlf(self):
        # `neura rename` changes the renamed names and nothing else of a
        # CR LF file.
        path = self.root / 'crlf-rename.nra'
        path.write_bytes(b'let value = 1;\r\nlet twice = value + value;\r\n')
        result = subprocess.run([BINARY, 'rename', path, '1:5', 'amount'], capture_output=True, text=True,
                                cwd=self.root)
        self.assertEqual(result.returncode, 0, result.stderr)
        self.assertEqual(path.read_bytes(), b'let amount = 1;\r\nlet twice = amount + amount;\r\n')

    @unittest.skipUnless(os.name == 'nt', 'drive letters are Windows paths')
    def test_drive_letter_case_and_encoded_colon_name_one_document(self):
        # Editors send file:///c%3A/... for C:/...: both name one document,
        # and the compiler finds its unsaved text.
        module = self.root / 'math.nra'
        main = self.root / 'main.nra'
        drive, rest = module.as_uri()[len('file:///'):].split(':', 1)
        editor_uri = 'file:///' + drive.lower() + '%3A' + rest
        self.client.notify('textDocument/didOpen', {'textDocument': {
            'uri': editor_uri, 'languageId': 'neura', 'version': 1,
            'text': 'let Math = module (\n    export let add = func(a: int32, b: int32) -> int32 => a + b;\n);\n'}})
        symbols = self.client.request('textDocument/documentSymbol', params(module))
        self.assertEqual([s['name'] for s in symbols], ['Math'])
        self.client.open(main, 'import Math as math;\nconst compute = func -> int32 => math.add(2, 3);\n')
        definition = self.client.request('textDocument/definition', params(main, 1, 38))
        self.assertEqual(definition['uri'], editor_uri)

    def test_real_entry_detection_and_configuration(self):
        path = self.root / 'app.nra'
        source = ('import Std.Program as program;\n'
                  'let App = module:program.Entry (\n'
                  ' export let main = func(args: string[]) -> program.ExitCode {\n'
                  '  return program.ExitCode.Ok;\n'
                  ' };\n'
                  ');\n'
                  'const main = func -> void {};\n')
        self.client.open(path, source)
        entries = self.client.request('neura/entryPoints', params(path))
        self.assertEqual(len(entries), 1)
        self.assertEqual(entries[0]['name'], 'App.main')
        lenses = self.client.request('textDocument/codeLens', params(path))
        self.assertEqual([lens['command']['title'] for lens in lenses], ['Run', 'Build', 'Debug'])
        self.client.notify('workspace/didChangeConfiguration', {'settings': {'neura': {'codeLens': {'enabled': False}}}})
        self.assertEqual(self.client.request('textDocument/codeLens', params(path)), [])

    def test_entry_points_preserve_open_symlink_uri(self):
        actual = self.root / 'actual'
        actual.mkdir()
        alias = self.root / 'alias'
        link_directory(alias, actual)
        path = alias / 'app.nra'
        source = ('import Std.Program as program;\n'
                  'let App = module:program.Entry (\n'
                  ' export let main = func(args: string[]) -> program.ExitCode {\n'
                  '  return program.ExitCode.Ok;\n'
                  ' };\n'
                  ');\n')
        self.client.open(path, source)
        entries = self.client.request('neura/entryPoints', params(path))
        self.assertEqual(len(entries), 1)
        self.assertEqual(entries[0]['uri'], path.as_uri())
        lenses = self.client.request('textDocument/codeLens', params(path))
        self.assertEqual([lens['command']['title'] for lens in lenses], ['Run', 'Build', 'Debug'])

    def test_formatting_and_readonly_property_classification(self):
        path = self.root / 'accessors.nra'
        source = ('let Account = class (\n'
                  ' export let balance: int64 = 0;\n'
                  '  | get: balance;\n'
                  '  | set: balance = value;\n'
                  ');\n'
                  'const read = func(account: Account) -> int64 => account.balance;\n')
        self.client.open(path, source)
        tokens = self.client.request('textDocument/semanticTokens/full', params(path))['data']
        types = tokens[3::5]
        self.assertIn(22, types)  # getter declaration
        self.assertIn(23, types)  # setter declaration
        self.assertIn(24, types)  # resolved getter invocation
        edits = self.client.request('textDocument/formatting', {**params(path),
                                     'options': {'tabSize': 4, 'insertSpaces': True}})
        self.assertTrue(edits)
        self.assertIn('| get:', edits[0]['newText'])

    def test_character_literal_token_and_inferred_char_hover(self):
        # A character literal has its own token type, not a number's, and
        # the hover of a local inferred from one, or from a char method,
        # names `char`.
        path = self.root / 'characters.nra'
        source = ("const f = func(c: char) -> bool {\n"
                  "    let q = 'x';\n"
                  "    let up = c.to_upper();\n"
                  "    return up == q && b'y' == 121u8;\n"
                  "};\n")
        self.client.open(path, source)
        legend = self.client.capabilities['semanticTokensProvider']['legend']['tokenTypes']
        data = self.client.request('textDocument/semanticTokens/full', params(path))['data']
        line = column = 0
        kinds = {}
        for at in range(0, len(data), 5):
            line += data[at]
            column = column + data[at + 1] if data[at] == 0 else data[at + 1]
            kinds[(line, column)] = legend[data[at + 3]]
        self.assertEqual(kinds[(1, 12)], 'neuraCharacter')
        self.assertEqual(kinds[(3, 22)], 'number')
        for line, column in ((1, 8), (2, 8)):
            hover = self.client.request('textDocument/hover', params(path, line, column))
            self.assertIn(': char', hover['contents']['value'])

    def test_semantic_keywords_of_the_new_forms(self):
        # A copy's `with` and both tokens of `!is` are keywords, as `loop`
        # and `unless` are.
        path = self.root / 'forms.nra'
        source = ('const User = record (id: int64, name: string);\n'
                  'let Shape = class ( export let a = 1; );\n'
                  'const f = func(c: bool, u: User, s: Shape) -> bool {\n'
                  '    let v = with(u) { name: "x" };\n'
                  '    loop {\n'
                  '        break;\n'
                  '    }\n'
                  '    return unless (c) s !is Shape;\n'
                  '    return false;\n'
                  '};\n')
        self.client.open(path, source)
        data = self.client.request('textDocument/semanticTokens/full', params(path))['data']
        line = column = 0
        keywords = set()
        for index in range(0, len(data), 5):
            line += data[index]
            column = data[index + 1] if data[index] else column + data[index + 1]
            if data[index + 3] == 14:
                keywords.add((line, column, data[index + 2]))
        self.assertIn((3, 12, 4), keywords)   # with
        self.assertIn((4, 4, 4), keywords)    # loop
        self.assertIn((7, 11, 6), keywords)   # unless
        self.assertIn((7, 24, 1), keywords)   # the '!' of '!is'
        self.assertIn((7, 25, 2), keywords)   # its 'is'

    def test_semantic_byte_literal_is_one_token(self):
        # A byte literal is one token with its `b`, coloured as a number, as
        # the character literal is; a comment or a line break may follow it.
        path = self.root / 'bytes.nra'
        source = ("let a = b'}'; // b'x'\n"
                  "let q = $\"{b'\\''}\";\n"
                  "let v = [b'{',\n"
                  "    b'\"'];\n")
        self.client.open(path, source)
        data = self.client.request('textDocument/semanticTokens/full', params(path))['data']
        line = column = 0
        tokens = {}
        for index in range(0, len(data), 5):
            line += data[index]
            column = data[index + 1] if data[index] else column + data[index + 1]
            tokens[(line, column)] = (data[index + 2], data[index + 3])
        self.assertEqual(tokens.get((0, 8)), (4, 18))    # b'}'
        self.assertEqual(tokens.get((1, 11)), (5, 18))   # b'\'' in a hole
        self.assertEqual(tokens.get((2, 9)), (4, 18))    # b'{'
        self.assertEqual(tokens.get((3, 4)), (4, 18))    # b'"'
        self.assertNotIn((0, 9), tokens)

    def test_character_literal_is_a_char(self):
        # A character literal is a `char` (docs/lang/Types.md, Characters):
        # no diagnostic, hover names the type, the literal is one token of
        # its own type, and a `char` value completes the companion's functions.
        path = self.root / 'characters.nra'
        source = "import Std.Core.Character as character;\nlet letter: char = '\u00e9';\nlet upper = letter.to_upper();\nlet same = character.is_letter(upper);\n"
        self.client.open(path, source)
        self.client.request('textDocument/documentSymbol', params(path))
        diagnostics = [n['params']['diagnostics'] for n in self.client.notifications
                       if n.get('method') == 'textDocument/publishDiagnostics'
                       and n['params']['uri'] == path.as_uri()][-1]
        self.assertEqual(diagnostics, [])
        hover = self.client.request('textDocument/hover', params(path, 1, 5))
        self.assertIn('char', hover['contents']['value'])
        data = self.client.request('textDocument/semanticTokens/full', params(path))['data']
        line = column = 0
        tokens = {}
        for index in range(0, len(data), 5):
            line += data[index]
            column = data[index + 1] if data[index] else column + data[index + 1]
            tokens[(line, column)] = (data[index + 2], data[index + 3])
        self.assertEqual(tokens.get((1, 19)), (3, 30))
        completion = self.client.request('textDocument/completion', params(path, 2, 19))
        labels = [item['label'] for item in completion['items']]
        self.assertIn('is_letter', labels)
        self.assertIn('to_upper', labels)

    def test_comparison_chain_is_published_with_its_fix(self):
        # A retired comparison chain is E0292, one diagnostic for the chain;
        # its quick fix writes each comparison: the subject again for a
        # parameter, and a temporary before the statement for a call.
        path = self.root / 'chains.nra'
        source = ("const next = func() -> int => 2;\n"
                  "const small = func(x: int) -> bool => x == 1 or 2 or 3;\n"
                  "const read = func() -> bool {\n"
                  "    return next() != 4 and 5;\n"
                  "};\n")
        self.client.open(path, source)
        self.client.request('textDocument/documentSymbol', params(path))
        diagnostics = [n['params']['diagnostics'] for n in self.client.notifications
                       if n.get('method') == 'textDocument/publishDiagnostics'
                       and n['params']['uri'] == path.as_uri()][-1]
        self.assertEqual([(d['code'], d['range']['start']) for d in diagnostics],
                         [('E0292', {'line': 1, 'character': 38}), ('E0292', {'line': 3, 'character': 11})])

        def fix(line, character):
            position = {'line': line, 'character': character}
            actions = self.client.request('textDocument/codeAction', {
                **params(path), 'range': {'start': position, 'end': position},
                'context': {'diagnostics': diagnostics}})
            return [edit for action in actions if action['kind'] == 'quickfix' and 'edit' in action
                    for change in action['edit']['documentChanges'] for edit in change['edits']]

        self.assertEqual([edit['newText'] for edit in fix(1, 39)], ['|| x ==', '|| x =='])
        self.assertEqual([edit['newText'] for edit in fix(3, 12)],
                         ['const chain_subject = next();\n    ', 'chain_subject', '&& chain_subject !='])

    def test_missing_reference_mark_is_published_with_its_fix(self):
        # A place bound as a reference without '&' is E0286, one diagnostic
        # for each position; its quick fix writes '&' before the place, and
        # a '&' before a by-value argument is E0293, whose fix removes it.
        path = self.root / 'references.nra'
        source = ("const increment = func(value: &int) {\n"
                  "    ++value;\n"
                  "};\n"
                  "const shown = func(value: int) -> string => value.to_string();\n"
                  "const run = func {\n"
                  "    let count = 1;\n"
                  "    increment(count);\n"
                  "    let text = shown(&count);\n"
                  "};\n")
        self.client.open(path, source)
        self.client.request('textDocument/documentSymbol', params(path))
        diagnostics = [n['params']['diagnostics'] for n in self.client.notifications
                       if n.get('method') == 'textDocument/publishDiagnostics'
                       and n['params']['uri'] == path.as_uri()][-1]
        self.assertEqual([(d['code'], d['range']['start']) for d in diagnostics],
                         [('E0286', {'line': 6, 'character': 14}), ('E0293', {'line': 7, 'character': 21})])

        def fix(line, character):
            position = {'line': line, 'character': character}
            actions = self.client.request('textDocument/codeAction', {
                **params(path), 'range': {'start': position, 'end': position},
                'context': {'diagnostics': diagnostics}})
            return [(edit['range']['start'], edit['newText'])
                    for action in actions if action['kind'] == 'quickfix' and 'edit' in action
                    for change in action['edit']['documentChanges'] for edit in change['edits']]

        self.assertEqual(fix(6, 15), [({'line': 6, 'character': 14}, '&')])
        self.assertEqual(fix(7, 21), [({'line': 7, 'character': 21}, '')])

    def test_retired_string_chain_is_published_with_its_fix(self):
        # A string chain is E0287, one diagnostic for the whole chain, whose
        # quick fix writes '+' for each '..'; the statement 'place ..= text;'
        # is E0287 too, and its fix writes '+='.
        path = self.root / 'joins.nra'
        source = ("const greet = func(name: string) -> string {\n"
                  "    let line = \"Hello, \" .. name .. \".\";\n"
                  "    line ..= \"!\";\n"
                  "    return line;\n"
                  "};\n")
        self.client.open(path, source)
        self.client.request('textDocument/documentSymbol', params(path))
        diagnostics = [n['params']['diagnostics'] for n in self.client.notifications
                       if n.get('method') == 'textDocument/publishDiagnostics'
                       and n['params']['uri'] == path.as_uri()][-1]
        self.assertEqual([(d['code'], d['range']['start']) for d in diagnostics],
                         [('E0287', {'line': 1, 'character': 15}), ('E0287', {'line': 2, 'character': 9})])

        def fix(line, character):
            position = {'line': line, 'character': character}
            actions = self.client.request('textDocument/codeAction', {
                **params(path), 'range': {'start': position, 'end': position},
                'context': {'diagnostics': diagnostics}})
            return [(edit['range']['start'], edit['newText'])
                    for action in actions if action['kind'] == 'quickfix' and 'edit' in action
                    for change in action['edit']['documentChanges'] for edit in change['edits']]

        self.assertEqual(fix(1, 16), [({'line': 1, 'character': 25}, '+'), ({'line': 1, 'character': 33}, '+')])
        self.assertEqual(fix(2, 9), [({'line': 2, 'character': 9}, '+=')])

    def published(self, path, client=None):
        client = client or self.client
        client.request('textDocument/documentSymbol', params(path))
        return [n['params']['diagnostics'] for n in client.notifications
                if n.get('method') == 'textDocument/publishDiagnostics'
                and n['params']['uri'] == path.as_uri()][-1]

    def quick_fixes(self, path, diagnostic, client=None):
        client = client or self.client
        actions = client.request('textDocument/codeAction', {
            **params(path), 'range': diagnostic['range'], 'context': {'diagnostics': [diagnostic]}})
        return [[edit['newText'] for change in action['edit']['documentChanges'] for edit in change['edits']]
                for action in actions if action['kind'] == 'quickfix' and 'edit' in action]

    def test_retired_tuples_are_published_once_with_their_fixes(self):
        # A tuple type in square brackets is E0276 and a tuple literal in
        # them E0288, each published once with its quick fix; lowering's
        # notes of how it typed a bracket literal are never published, on
        # the valid array literal or with the error that typeof(1) needs.
        types = self.root / 'types.nra'
        self.client.open(types, 'let q: [int32, bool] = (2, true);\n')
        diagnostics = self.published(types)
        self.assertEqual([(d['code'], d['range']['start']) for d in diagnostics],
                         [('E0276', {'line': 0, 'character': 7})])
        self.assertEqual(self.quick_fixes(types, diagnostics[0]), [['(', ')']])
        for order in ('literal first', 'typeof first'):
            literals = self.root / ('literals-' + order.split()[0] + '.nra')
            lines = ['let p: (int32, string) = [1, "a"];', 'let xs: int32[] = [1, 2];', 'let t = typeof(1);']
            if order == 'typeof first':
                lines.reverse()
            self.client.open(literals, '\n'.join(lines) + '\n')
            diagnostics = self.published(literals)
            line = lines.index('let p: (int32, string) = [1, "a"];')
            self.assertEqual([(d['code'], d['range']['start']) for d in diagnostics],
                             [('E0288', {'line': line, 'character': 25})], order)
            self.assertEqual(self.quick_fixes(literals, diagnostics[0]), [['(', ')']])

    RESOURCE = ('import Std.Io.Closeable as closeable;\n'
                'import * from Std.Core.Result;\n'
                'import * from Std.Core.Unit;\n'
                'let Resource = class implements closeable.Closeable (\n'
                '    export let close = func -> Result<Unit> => Result<Unit>.Ok(Unit.Value);\n'
                ');\n')
    # One small program for each retired form whose diagnostic carries a
    # machine-applicable fix (docs/lang/Neura0.3.1.md).
    RETIRED_FORMS = (
        ('E0220', RESOURCE + 'const work = func() -> Result<Unit> {\n'
                             '    using (let source = new Resource()) {\n    }\n'
                             '    return Result<Unit>.Ok(Unit.Value);\n};\n'),
        ('E0272', '#Note("Initial count")\nlet count = 1;\n'),
        ('E0273', 'let Shape = class (\n    export let name = func -> string => "shape";\n);\n'
                  'let Square = class : Shape (\n    export let.override name = func -> string => "square";\n);\n'),
        ('E0275', 'let console = import:Std.Io.Console;\nconst greet = func {\n    console.print_line("hello");\n};\n'),
        ('E0276', 'let q: [int32, bool] = (2, true);\n'),
        ('E0277', 'const ready = func(done: bool) -> bool => not done;\n'),
        ('E0278', 'const larger = func(a: int32, b: int32) -> int32 => a > b ? a : b;\n'),
        ('E0279', 'const pick = func(ready: bool) -> string {\n    return if (ready) -> "go"; else -> "wait";\n};\n'),
        ('E0280', 'const first = func(items: int[]) -> int {\n    return 0 unless items.length > 0;\n'
                  '    return items[0];\n};\n'),
        ('E0281', 'const first = func(n: int) -> int {\n    let i = 0;\n    do {\n        i += 1;\n'
                  '        if (i * i >= n) {\n            return i;\n        }\n    }\n};\n'),
        ('E0282', RESOURCE + 'const work = func() -> Result<Unit> {\n'
                             '    using (source = new Resource()) {\n    }\n'
                             '    return Result<Unit>.Ok(Unit.Value);\n};\n'),
        ('E0283', 'const User = record (id: int64, name: string);\nlet user = User(7, "Ada");\n'
                  'let renamed = new with(user) { name: "Grace" };\n'),
        ('E0284', 'const total = func(record: int) -> int => record + 1;\n'),
        ('E0286', 'const increment = func(value: &int) {\n    ++value;\n};\n'
                  'const run = func {\n    let count = 1;\n    increment(count);\n};\n'),
        ('E0287', 'const greet = func(name: string) -> string => "Hello, " .. name;\n'),
        ('E0288', 'let p: (int32, string) = [1, "a"];\n'),
        ('E0291', 'let Shape = class (\n    export let sides: int = 0;\n);\n'
                  'let Circle = class : Shape (\n    export let radius: int = 1;\n);\n'
                  'const plain = func(shape: Shape) -> bool => shape is not Circle;\n'),
        ('E0292', 'const small = func(x: int) -> bool => x == 1 or 2;\n'),
        ('E0293', 'const shown = func(value: int) -> string => value.to_string();\n'
                  'const run = func {\n    let count = 1;\n    let text = shown(&count);\n};\n'),
        ('E0294', '.Sealed\nlet Shape = class ();\n'),
    )

    @staticmethod
    def applied(source, edits):
        lines = source.split('\n')
        starts = [0]
        for line in lines:
            starts.append(starts[-1] + len(line) + 1)
        offset = lambda position: starts[position['line']] + position['character']
        for edit in sorted(edits, key=lambda e: offset(e['range']['start']), reverse=True):
            source = (source[:offset(edit['range']['start'])] + edit['newText'] +
                      source[offset(edit['range']['end']):])
        return source

    def test_each_retired_form_is_published_once_with_a_preferred_fix(self):
        # The fix of each retired form is published once, as a preferred
        # quick fix and in the fix-all action, and the program it writes has
        # no diagnostic.
        for code, source in self.RETIRED_FORMS:
            with self.subTest(code=code):
                path = self.root / f'retired-{code}.nra'
                self.client.open(path, source)
                diagnostics = self.published(path)
                self.assertEqual([d['code'] for d in diagnostics], [code])
                actions = self.client.request('textDocument/codeAction', {
                    **params(path), 'range': diagnostics[0]['range'], 'context': {'diagnostics': diagnostics}})
                fixes = [action for action in actions if action['kind'] == 'quickfix' and 'edit' in action]
                self.assertEqual(len(fixes), 1, actions)
                self.assertTrue(fixes[0]['isPreferred'])
                edits = [edit for change in fixes[0]['edit']['documentChanges'] for edit in change['edits']]
                fix_all = [action for action in actions if action['kind'] == 'source.fixAll.neura']
                place = lambda edit: (edit['range']['start']['line'], edit['range']['start']['character'])
                self.assertEqual(sorted((edit for action in fix_all for change in action['edit']['documentChanges']
                                         for edit in change['edits']), key=place), sorted(edits, key=place))
                self.client.notify('textDocument/didChange', {
                    'textDocument': {'uri': path.as_uri(), 'version': 2},
                    'contentChanges': [{'text': self.applied(source, edits)}]})
                self.assertEqual(self.published(path), [])

    def test_retired_forms_without_a_fix_and_fixes_that_may_be_wrong(self):
        # A retired form whose fix is not certain has no quick fix edit.
        cases = (('E0274', 'let Shape = class (\n    export let size = func -> int => 1;\n);\n'
                           'let Square = class : Shape (\n'
                           '    export override override let size = func -> int => 2;\n);\n'),
                 ('E0289', 'let size = func(c: bool) -> int32 => if (c) { 1 } else 2;\n'))
        for code, source in cases:
            with self.subTest(code=code):
                path = self.root / f'unfixed-{code}.nra'
                self.client.open(path, source)
                diagnostics = self.published(path)
                self.assertEqual([d['code'] for d in diagnostics], [code])
                self.assertEqual(self.quick_fixes(path, diagnostics[0]), [])
        # A suggestion marked MaybeIncorrect, such as the nearest tag name at
        # an edit distance over two, is offered as a quick fix that is not
        # preferred and is left out of the fix-all action; one marked
        # MachineApplicable is preferred.
        for name, preferred in (('Deprecatd', True), ('Deprecatedxyz', False)):
            with self.subTest(tag=name):
                path = self.root / f'tag-{name}.nra'
                self.client.open(path, f'.{name}("old")\nlet count = 1;\n')
                diagnostics = self.published(path)
                self.assertEqual([d['code'] for d in diagnostics], ['E0900'])
                actions = self.client.request('textDocument/codeAction', {
                    **params(path), 'range': diagnostics[0]['range'], 'context': {'diagnostics': diagnostics}})
                fixes = [action for action in actions if action['kind'] == 'quickfix' and 'edit' in action]
                self.assertEqual([(action['isPreferred'], [edit['newText'] for change in action['edit']['documentChanges']
                                                           for edit in change['edits']]) for action in fixes],
                                 [(preferred, ['Deprecated'])])
                self.assertEqual(any(action['kind'] == 'source.fixAll.neura' for action in actions), preferred)

    # A program for each word that completion may offer: the word written as
    # a statement or declaration, and as a value.
    WORD_STATEMENTS = {
        'let': 'let z = 1;', 'const': 'const z = 1;', 'last': 'last z = 1;', 'if': 'if (true) { }',
        'while': 'while (true) { }', 'loop': 'loop { break; }', 'do': 'do { } while (false);',
        'for': 'for (let i = 0; i < 1; i++) { }', 'return': 'return;', 'match': 'match (E.A) { E.A => { }, E.B => { } }',
        'scope': 'scope { }', 'spawn': 'spawn work();', 'select': 'select { let v = inbox().receive() => { } }',
        'defer': 'defer work();',
        'using': 'using (const r = new Resource()) { }', 'yield': 'yield 1;', 'new': 'new Cell(1);',
        'with': 'with (P(1)) { x: 2 };', 'typeof': 'typeof(1);', 'nameof': 'nameof(work);',
        'export': 'export let z = 1;', 'static': 'static const z = func() -> int => 1;',
        'override': 'export override let value = func() -> bool => true;', 'sealed': 'sealed let Z = class ( );',
        'synchronized': 'synchronized let Z = class ( );',
        'extension': 'extension const z = func(x: int) -> int => x;', 'proof': 'proof let AlwaysTrue: {==};',
        'import': 'import Std.Io.Console;', 'break': 'break;', 'continue': 'continue;', 'else': 'else { }',
    }
    WORD_VALUES = {
        'if': 'if (true) 1 else 2', 'match': 'match (E.A) { E.A => 1, E.B => 2 }', 'new': 'new Cell(1)',
        'with': 'with (P(1)) { x: 2 }', 'typeof': 'typeof(1)', 'nameof': 'nameof(work)', 'nil': 'nil as P?',
        'true': 'true', 'false': 'false', 'func': 'func() -> int => 1', 'iterator': 'iterator() -> int { yield 1; }',
        'spawn': 'spawn make()', 'class': 'class ( )', 'interface': 'interface ( )', 'module': 'module ( )',
        'enum': 'enum (A)', 'record': 'record (x: int)', 'singleton': 'singleton ( )',
        'derive': 'derive json.Codec<P>', 'law': 'law (\n    claim: { true == true : bool };\n)',
        'invariant': 'invariant law (\n    holds: true;\n)',
        'unless': 'unless (false) 1', 'else': 'else 2',
    }
    # Typed places: what the word is written as there.
    WORD_IN_CONDITION = {
        'if': 'if (true) true else false', 'match': 'match (E.A) { E.A => true, E.B => false }',
        'new': 'new Cell(1).x == 1', 'with': 'with (P(1)) { x: 2 }.x == 2', 'typeof': 'typeof(1) == typeof(2)',
        'nameof': 'nameof(work) == "work"',
    }
    WORD_PLACES = (
        # (name, text with § where the word is written, words read as statements, words that must be offered,
        #  words written otherwise there)
        ('file', 'let a = 1;\n§\n', True, {'let', 'export', 'sealed', 'extension', 'import', 'loop'}, {}),
        ('file start', '§\n', True, {'let', 'export', 'import'}, {}),
        ('after a modifier', 'export §\n', True, {'let', 'const', 'sealed', 'extension'}, {}),
        ('after a modifier in a class', 'let C = class: Shape (\n    export §\n);\n', True, {'let', 'static', 'override'},
         {'override': 'override let value = func() -> bool => true;'}),
        ('after static', 'let C = class (\n    export static §\n);\n', True, {'let', 'const'}, {}),
        ('after an else', 'const f = func() {\n    if (true) { } else §\n};\n', True, {'if'}, {}),
        ('initializer', 'const a = §;\n', False, {'derive', 'class', 'record', 'if', 'with'}, {}),
        ('open initializer', 'let a = §;\n', False, {'derive', 'class', 'interface', 'if', 'with'}, {}),
        ('last initializer', 'last a = §;\n', False, {'if', 'with', 'new'}, {}),
        ('module member', 'let M = module:Base (\n    §\n);\n', True, {'let', 'export', 'extension', 'proof', 'override'},
         {'override': '.Pure\n    export override let value = func() -> bool => true;'}),
        ('module initializer', 'let M = module (\n    export const a = §;\n);\n', False, {'law', 'derive'}, {}),
        ('class member', 'let C = class: Shape (\n    §\n);\n', True, {'let', 'export', 'override', 'static'}, {}),
        ('generic class member', 'let C = class<T> (\n    let a = 1;\n    §\n);\n', True, {'let', 'export'},
         {'override': 'export override let to_string = func() -> string => "c";'}),
        ('class initializer', 'let C = class (\n    export const a = §;\n);\n', False, {'if', 'class', 'invariant'}, {}),
        ('class header', 'const H = class (§x: int) (\n);\n', True, {'export', 'let'},
         {'export': 'export z: int, ', 'let': 'let z: int?, '}),
        ('class header after export', 'const H = class (export §x: int) (\n);\n', True, {'let'},
         {'let': 'let '}),
        ('class body after a header', 'const H = class (x: int) (\n    §\n);\n', True, {'let', 'export', 'const'},
         {'override': 'export override const to_string = func() -> string => "h";'}),
        ('interface member', 'let I = interface (\n    §\n);\n', True, {'let', 'export', 'static'},
         {'let': 'let z = func() -> int;', 'export': 'export let z = func() -> int;',
          'static': 'static const z = func() -> int;', 'const': 'const z = func() -> int => 1;'}),
        ('function', 'const f = func() {\n    §\n};\n', True,
         {'let', 'loop', 'do', 'with', 'typeof', 'if', 'defer', 'match', 'return'}, {}),
        ('loop', 'const f = func() {\n    while (true) {\n        §\n    }\n};\n', True, {'break', 'continue', 'loop'}, {}),
        ('loop word', 'const f = func() {\n    loop {\n        §\n    }\n};\n', True, {'break', 'continue'}, {}),
        ('scope', 'const f = func() {\n    scope {\n        §\n    }\n};\n', True, {'spawn', 'let'}, {}),
        ('lambda in a loop', 'const f = func() {\n    while (true) {\n        let g = func() {\n            §\n'
         '        };\n    }\n};\n', True, {'return', 'let'}, {}),
        ('loop in a lambda', 'let ys = [1, 2].map(func(x: int) -> int {\n    while (true) {\n        §\n    }\n'
         '    return x;\n});\n', True, {'break'}, {'return': 'return 1;'}),
        ('generator', 'const g = iterator() -> int {\n    §\n};\n', True, {'yield', 'return'}, {}),
        ('loop in a generator', 'const g = iterator() -> int {\n    while (true) {\n        if (true) {\n            §\n'
         '        }\n    }\n};\n', True, {'yield', 'break'}, {}),
        ('function without parameters', 'const g = func {\n    §\n};\n', True, {'let', 'return', 'if'}, {}),
        ('function with only a result', 'let C = class (\n    export let f = func -> int {\n        §\n'
         '        return 1;\n    };\n);\n', True, {'let', 'return'}, {'return': 'return 2;'}),
        ('generator without parameters', 'const g = iterator -> int {\n    while (true) {\n        §\n    }\n};\n',
         True, {'yield', 'break', 'let'}, {'return': 'return;'}),
        ('after an if block', 'const f = func() {\n    if (true) { }\n    §\n};\n', True, {'else'}, {}),
        ('function returning a result', 'const f = func() -> Result<Unit> {\n    §\n    return Result<Unit>.Ok(Unit.Value);\n};\n',
         True, {'using', 'defer', 'return'}, {'return': 'return Result<Unit>.Ok(Unit.Value);'}),
        ('function initializer', 'const f = func() {\n    let x = §;\n};\n', False, {'if', 'with', 'match', 'new'}, {}),
        ('after return', 'const f = func() -> int {\n    return §;\n};\n', False, {'unless', 'if', 'match'},
         {'new': 'new Cell(1).x', 'with': 'with (P(1)) { x: 2 }.x', 'typeof': 'typeof(1).hash_code() as int',
          'nameof': 'nameof(work).byte_length', 'nil': None,
          'unless': 'unless (false) 1;\n    return 0', 'true': None, 'false': None, 'func': None,
          'iterator': None}),
        ('argument', 'const f = func() {\n    keep(§);\n};\n', False, {'if', 'new'}, {'nil': None}),
        ('condition', 'const f = func() {\n    if (§) { }\n};\n', False, {'true', 'nameof'},
         dict(WORD_IN_CONDITION, nil=None, iterator=None, func=None)),
        ('if value', 'const f = func() -> int {\n    let x = if (true) 1 §;\n    return x;\n};\n', False, {'else'}, {}),
        ('tag arguments', '.Since(§)\nlet z = 1;\n', False, set(), {'true': None, 'false': None}),
        ('match arm value', 'const f = func() -> int {\n    return match (E.A) {\n        E.A => §,\n        E.B => 2,\n    };\n};\n',
         False, {'if', 'match', 'new'},
         {'new': 'new Cell(1).x', 'with': 'with (P(1)) { x: 2 }.x', 'typeof': None, 'nameof': None, 'nil': None,
          'true': None, 'false': None, 'func': None, 'iterator': None}),
        ('iterable', 'const f = func() {\n    for (let i in §) { }\n};\n', False, {'if', 'match'},
         {'if': 'if (true) [1] else [2]', 'match': 'match (E.A) { E.A => [1], E.B => [2] }', 'new': None,
          'with': None, 'typeof': None, 'nameof': None, 'nil': None, 'true': None, 'false': None, 'func': None,
          'iterator': 'iterator() -> int { yield 1; }()'}),
        ('type argument', 'const f = func() {\n    let (o, i, c) = channels.open<§>(1);\n};\n', False, {'func'},
         {'func': 'func() -> int'}),
    )
    JSON_IMPORT = 'import Std.Encoding.Json as json;\n'
    WORD_HEAD = ('import Std.Concurrent.Channel as channels;\n'
                 'import Std.Io.Closeable as closeable;\nimport * from Std.Core.Result;\nimport * from Std.Core.Unit;\n'
                 'let Resource = class implements closeable.Closeable (\n'
                 '    export let close = func -> Result<Unit> => Result<Unit>.Ok(Unit.Value);\n);\n'
                 'const P = record (x: int);\nlet Cell = class (export x: int);\nconst work = func() { };\n'
                 'const inbox = func() -> channels.Receiver<int> {\n    let (o, i, c) = channels.open<int>(1);\n'
                 '    return i;\n};\n'
                 'const make = func() -> int => 1;\nconst keep = func<T>(v: T) { };\nconst E = enum (A, B);\n'
                 'let Shape = class (\n    export let value = func() -> bool => false;\n);\n'
                 'let Base = module (\n    .Pure\n    export let value = func() -> bool => true;\n\n'
                 '    export let AlwaysTrue = law (\n        claim: { value() == true : bool };\n    );\n);\n')

    # The kinds of definition a declaring word allows in an initializer
    # outside a function (E0582, E0583): `let` what stays open, `const` what
    # is closed, `last` none; a function at file level or a static one needs
    # `const`; a module is no static member (E0501); a law is a module's.
    DEFINITION_WORDS = {'class', 'interface', 'module', 'enum', 'record', 'singleton', 'derive', 'law', 'func',
                        'iterator'}
    DECLARING_PLACES = (
        ('let a = §;\n', {'class', 'interface', 'module', 'derive'}),
        ('const a = §;\n', {'class', 'module', 'enum', 'record', 'singleton', 'derive', 'func', 'iterator'}),
        ('last a = §;\n', set()),
        ('let M = module (\n    export let a = §;\n);\n',
         {'class', 'interface', 'module', 'derive', 'law', 'func', 'iterator'}),
        ('let M = module (\n    export const a = §;\n);\n',
         {'class', 'module', 'enum', 'record', 'singleton', 'derive', 'law', 'func', 'iterator'}),
        ('let M = module (\n    export last a = §;\n);\n', {'law'}),
        ('let C = class (\n    export let a = §;\n);\n', {'class', 'interface', 'module', 'func', 'iterator'}),
        ('let C = class (\n    export const a = §;\n);\n', {'class', 'module', 'enum', 'record', 'func', 'iterator'}),
        ('let C = class (\n    export last a = §;\n);\n', set()),
        ('let C = class (\n    export static let a = §;\n);\n', {'class', 'interface'}),
        ('let C = class (\n    export static const a = §;\n);\n',
         {'class', 'enum', 'record', 'singleton', 'func', 'iterator'}),
        ('const f = func() {\n    last a = §;\n};\n', {'func', 'iterator'}),
        # A definition takes no type annotation (E0208).
        ('let C = class (\n    export let size: int = §;\n);\n', {'func', 'iterator'}),
    )

    def test_completion_after_a_declaring_word_offers_the_kinds_it_allows(self):
        for index, (text, expected) in enumerate(self.DECLARING_PLACES):
            with self.subTest(text=text):
                at = text.index('§')
                source = text.replace('§', '')
                path = self.root / f'declaring{index}.nra'
                self.client.open(path, source)
                offered = {item['label'] for item in self.client.request(
                    'textDocument/completion', params(path, source.count('\n', 0, at),
                                                      at - source.rfind('\n', 0, at) - 1))['items']
                    if item['kind'] == 14}
                self.assertEqual(offered & self.DEFINITION_WORDS, expected)

    def test_completion_offers_only_words_that_parse_where_they_are_offered(self):
        # Each language word completion offers at a place is accepted there:
        # the program with the word written out has no error that the
        # program without it lacks. A word written otherwise at a typed place
        # (an alternative of None) is held to parse only, as no text of it has
        # the place's type there. The checks of every place run in one pool,
        # as each `neura check` is a process of its own.
        jobs = []
        for index, (name, text, statements, expected, alternatives) in enumerate(self.WORD_PLACES):
            with self.subTest(place=name):
                source = self.WORD_HEAD + text
                at = source.index('§')
                source = source.replace('§', '')
                line = source.count('\n', 0, at)
                path = self.root / f'place{index}.nra'
                self.client.open(path, source)
                offered = {item['label'] for item in self.client.request(
                    'textDocument/completion', params(path, line, at - source.rfind('\n', 0, at) - 1))['items']
                    if item['kind'] == 14}
                self.assertLessEqual(expected, offered)
                self.assertFalse(offered & {'not', 'promote', 'mut', 'virtual', 'and', 'or'}, offered)
                self.assertEqual('invariant' in offered, 'invariant' in expected)
                table = self.WORD_STATEMENTS if statements else self.WORD_VALUES
                # `derive json.Codec<P>` needs the codec library, which takes
                # most of a check's time in a Debug build: it is imported only
                # where `derive` is offered.
                if 'derive' in offered:
                    source, at = self.JSON_IMPORT + source, at + len(self.JSON_IMPORT)
                baseline = self.root / f'baseline{index}.nra'
                baseline.write_text(source)
                jobs.append((name, None, baseline, False))
                for word in sorted(offered):
                    self.assertIn(word, table, f'{word} offered at {name} has no program in the table')
                    if word in table:
                        written = self.root / f'written{index}_{word}.nra'
                        inserted = alternatives.get(word, table[word])
                        written.write_text(source[:at] + (inserted or table[word]) + source[at:])
                        jobs.append((name, word, written, inserted is None))

        def check(job):
            stderr = subprocess.run([BINARY, 'check', str(job[2])], capture_output=True, text=True).stderr
            return set(re.findall(r'error\[(E\d+)\]', stderr)), stderr

        with concurrent.futures.ThreadPoolExecutor(max(4, os.cpu_count() or 1)) as pool:
            results = list(pool.map(check, jobs))
        baselines = {name: codes for (name, word, _, _), (codes, _) in zip(jobs, results) if word is None}
        for (name, word, _, parse_only), (codes, stderr) in zip(jobs, results):
            if word is None:
                continue
            with self.subTest(place=name, word=word):
                new = codes - baselines[name]
                if parse_only:
                    new = {code for code in new if code.startswith('E02')}
                self.assertFalse(new, f'{word} at {name}:\n{stderr}')
        # Where no word begins anything, none is offered: in parameters, enum
        # variants, a match body, a with body, after a value and a member dot,
        # and after the type parameters of a definition.
        for index, text in enumerate(('let f = func(§) { };\n', 'let E = enum (A, §);\n',
                                      'let C = class<T>§ ( );\n', 'const g = func<T>§(x: T) { };\n',
                                      'let f = func(v: int) -> int {\n    return match (v) {\n        §\n    };\n};\n',
                                      'const P = record (x: int);\nlet q = with (P(1)) { § };\n',
                                      'let a = 1 §;\n', 'let s = "a";\nlet n = s.§;\n')):
            with self.subTest(text=text):
                at = text.index('§')
                source = text.replace('§', '')
                path = self.root / f'none{index}.nra'
                self.client.open(path, source)
                offered = {item['label'] for item in self.client.request(
                    'textDocument/completion', params(path, source.count('\n', 0, at),
                                                      at - source.rfind('\n', 0, at) - 1))['items']
                    if item['kind'] == 14}
                self.assertEqual(offered, set())

    def test_a_retired_type_in_a_for_head_is_published_once(self):
        # The parser reads a for head as a for-each first and again as a
        # three-part loop; its tuple type in square brackets is one E0276
        # with one quick fix.
        path = self.root / 'loop.nra'
        self.client.open(path, 'const f = func() {\n'
                               '    for (let t: [int32, int32] = (0, 0); t[0] < 3; t = (t[0] + 1, 0)) { }\n};\n')
        diagnostics = self.published(path)
        self.assertEqual([(d['code'], d['range']['start']) for d in diagnostics],
                         [('E0276', {'line': 1, 'character': 16})])
        self.assertEqual(self.quick_fixes(path, diagnostics[0]), [['(', ')']])

    def test_an_error_that_ends_lowering_publishes_no_note(self):
        # Without Std.Reflect.Core.TypeInfo, typeof(1) is E0701 and ends
        # lowering on an exit of its own; the retired literal found before
        # it is published with its fix, and the valid array has nothing.
        library = self.root / 'library'
        (library / 'std').mkdir(parents=True)
        client = Client(self.root, library)
        try:
            path = self.root / 'bare.nra'
            client.open(path, 'let xs: int32[] = [1, 2];\nlet p: (int32, string) = [1, "a"];\nlet t = typeof(1);\n')
            diagnostics = self.published(path, client)
            self.assertEqual(sorted((d['code'], d['range']['start']['line']) for d in diagnostics),
                             [('E0288', 1), ('E0701', 2)])
            self.assertEqual(self.quick_fixes(path, next(d for d in diagnostics if d['code'] == 'E0288'), client),
                             [['(', ')']])
        finally:
            client.close()

    def test_the_server_finds_the_standard_library_beside_it(self):
        # A client that names no standard library, in a workspace without
        # one, gets the one installed beside the server, as `neura check` does.
        client = Client(self.root, None)
        try:
            path = self.root / 'reflect.nra'
            client.open(path, 'let t = typeof(1);\n')
            self.assertEqual(self.published(path, client), [])
        finally:
            client.close()

    def test_tuples_in_parentheses_in_the_editor(self):
        # docs/lang/Types.md, Tuples: a destructured name has its definition,
        # hover and rename; hover and signature help write tuple types in
        # parentheses; the tokens are those of the bracket spelling.
        path = self.root / 'pairs.nra'
        source = ('const swap = func(pair: (int32, string)) -> (string, int32) {\n'
                  '    let (count,\n'
                  '         // the text\n'
                  '         text) = pair;\n'
                  '    return (text, count);\n'
                  '};\n'
                  'let one: (int32,) = (1,);\n'
                  'const use = func() -> (string, int32) => swap((1, "a"));\n')
        self.client.open(path, source)
        self.client.request('textDocument/documentSymbol', params(path))
        self.assertFalse(any(n['params']['diagnostics'] for n in self.client.notifications
                             if n.get('method') == 'textDocument/publishDiagnostics'))

        def hover(line, character):
            return self.client.request('textDocument/hover', params(path, line, character))['contents']['value']

        self.assertIn('text: string', hover(4, 12))
        self.assertIn('count: int32', hover(1, 9))
        self.assertIn('swap(pair: (int32, string)) -> (string, int32)', hover(0, 7))
        self.assertIn('let one: (int32,)', hover(6, 5))
        definition = self.client.request('textDocument/definition', params(path, 4, 12))
        self.assertEqual(definition['range'], {'start': {'line': 3, 'character': 9}, 'end': {'line': 3, 'character': 13}})
        rename = self.client.request('textDocument/rename', {**params(path, 4, 20), 'newName': 'number'})
        edits = sorted((e['range']['start']['line'], e['range']['start']['character'], e['newText'])
                       for change in rename['documentChanges'] for e in change['edits'])
        self.assertEqual(edits, [(1, 9, 'number'), (4, 18, 'number')])
        signature = self.client.request('textDocument/signatureHelp', params(path, 7, 48))
        self.assertEqual(signature['signatures'][0]['label'], 'swap(pair: (int32, string)) -> (string, int32)')
        tokens = self.client.request('textDocument/semanticTokens/full', params(path))['data']
        brackets = self.root / 'brackets.nra'
        self.client.open(brackets, source.replace('(int32, string)', '[int32, string]')
                         .replace('(string, int32)', '[string, int32]').replace('let (count,', 'let [count,')
                         .replace('text) = pair', 'text] = pair').replace('(text, count)', '[text, count]')
                         .replace('((1, "a"))', '([1, "a"])'))
        self.assertEqual(self.client.request('textDocument/semanticTokens/full', params(brackets))['data'], tokens)

if __name__ == '__main__':
    # The slowest tests are listed (Python 3.12 and later): the Windows debug build runs this file for minutes.
    unittest.main(**({'durations': 10} if sys.version_info >= (3, 12) else {}))
