#!/usr/bin/env python3
"""Real DAP/NVM integration: no mocked frames, events or execution."""
import hashlib
import json
import os
import pathlib
import queue
import re
import signal
import subprocess
import sys
import tempfile
import threading
import time
import unittest

NEURA = pathlib.Path(sys.argv.pop(1)).resolve() if len(sys.argv) > 1 else pathlib.Path('build/neura').resolve()


class Client:
    def __init__(self):
        self.process = subprocess.Popen([str(NEURA), 'debug', '--stdio'], stdin=subprocess.PIPE,
                                        stdout=subprocess.PIPE, stderr=subprocess.PIPE)
        self.messages = queue.Queue()
        self.events = []
        self.seq = 0
        threading.Thread(target=self._read, daemon=True).start()

    def _read(self):
        try:
            while True:
                headers = {}
                while True:
                    line = self.process.stdout.readline()
                    if not line:
                        status = self.process.wait(timeout=2)
                        error = self.process.stderr.read().decode(errors='replace')
                        self.messages.put(RuntimeError(f'adapter closed protocol stream ({status}): {error}'))
                        return
                    if line in (b'\r\n', b'\n'):
                        break
                    key, value = line.decode().split(':', 1)
                    headers[key.lower()] = value.strip()
                size = int(headers['content-length'])
                data = self.process.stdout.read(size)
                self.messages.put(json.loads(data))
        except BaseException as error:
            self.messages.put(error)

    def next(self, timeout=60):
        message = self.messages.get(timeout=timeout)
        if isinstance(message, BaseException):
            raise message
        return message

    def request(self, command, arguments=None, success=True, timeout=20):
        self.seq += 1
        data = json.dumps({'seq': self.seq, 'type': 'request', 'command': command,
                           'arguments': arguments or {}}).encode()
        self.process.stdin.write(b'Content-Length: ' + str(len(data)).encode() + b'\r\n\r\n' + data)
        self.process.stdin.flush()
        while True:
            result = self.next(timeout)
            if result.get('type') == 'response' and result.get('request_seq') == self.seq:
                if result['success'] != success:
                    raise AssertionError(result)
                return result.get('body', {}) if success else result
            self.events.append(result)

    def event(self, name, timeout=60):
        deadline = time.monotonic() + timeout
        while True:
            for i, message in enumerate(self.events):
                if message.get('event') == name:
                    return self.events.pop(i).get('body', {})
            self.events.append(self.next(max(.01, deadline - time.monotonic())))

    def close(self):
        if self.process.poll() is None:
            try:
                self.request('disconnect', timeout=2)
            except (OSError, queue.Empty, RuntimeError):
                pass
        try:
            self.process.wait(timeout=10)
        except subprocess.TimeoutExpired:
            self.process.kill()
            self.process.wait()
        # A disconnect written to an adapter that had just exited stays in
        # the pipe's buffer, and closing the pipe then fails to flush it.
        try:
            self.process.stdin.close()
        except OSError:
            pass
        self.process.stdout.close()
        self.process.stderr.close()


class DebugProtocol(unittest.TestCase):
    def setUp(self):
        self.directory = tempfile.TemporaryDirectory(prefix='neura-dap-')
        self.root = pathlib.Path(self.directory.name).resolve()
        self.client = Client()
        self.capabilities = self.client.request('initialize', {'adapterID': 'neura',
                                                'linesStartAt1': True, 'columnsStartAt1': True})

    def tearDown(self):
        self.client.close()
        self.directory.cleanup()

    def source(self, name, content):
        path = self.root / name
        # UTF-8 with LF, the same bytes on every host.
        path.write_bytes(content.encode('utf-8'))
        return path

    def launch(self, path, **options):
        self.client.request('launch', {'program': str(path), 'cwd': str(self.root), **options})
        self.client.event('initialized')

    def frame(self):
        threads = self.client.request('threads')['threads']
        stack = self.client.request('stackTrace', {'threadId': threads[0]['id']})['stackFrames']
        self.assertTrue(stack)
        return stack[0]

    def test_char_values_show_as_characters(self):
        # The image holds a `char` as a uint32 word; the NAME section marks
        # it, and an array or list of characters (docs/runtime/NVR.md,
        # Names), so a local, a field, a global and the elements of an array,
        # a list, a nested array and a tuple show as the character in the
        # variables, a watch and a hover. A watch compares a char with a char
        # only. A control, bidi or combining character shows escaped.
        source = '''import Std.Program as program;
let Box = class (
    export let letter: char = '\\u{E9}';
    export let init = func {};
);
let initial: char = 'Y';
const Mark = record (symbol: char, count: int32);
const check = func(param: char, xs: char[], items: List<char>, grid: char[][]) -> int32 {
    let mark = '\\u{202E}';
    let line = '\\n';
    let accent = '\\u{301}';
    let quote = '\\'';
    return if (param == xs[0] && items[0] == grid[0][0] && mark != line && accent != quote) 0 else 1;
};
let App = module:program.Entry (
    export override let main = func(args: string[]) -> program.ExitCode {
        let letter: char = '\\u{E9}';
        let smile = '\\u{1F600}';
        let pair: (char, int32) = ('q', 7);
        let box = new Box();
        let xs: char[] = ['a', '\\u{1F600}'];
        let items: List<char> = new(['a', 'b']);
        let grid: char[][] = [['a'], ['c', 'd']];
        let marks: Mark[] = [Mark('m', 1)];
        let pairs: (char, int32)[] = [('p', 2)];
        initial = 'Z';
        let code = letter as uint32;
        let checked = check('a', xs, items, grid);
        return if (code == 233 && checked == 0) program.ExitCode.Ok else program.ExitCode.Failure;
    };
);
'''
        path = self.source('chars.nra', source)
        self.launch(path)
        lines = source.splitlines()
        first = lines.index('        let code = letter as uint32;') + 1
        second = lines.index('    return if (param == xs[0] && items[0] == grid[0][0] && mark != line && accent != quote) 0 else 1;') + 1
        points = self.client.request('setBreakpoints', {'source': {'path': str(path)},
                                     'breakpoints': [{'line': first}, {'line': second}]})
        self.assertTrue(all(point['verified'] for point in points['breakpoints']))
        self.client.request('configurationDone')
        self.assertEqual(self.client.event('stopped')['reason'], 'breakpoint')
        frame = self.frame()
        scopes = self.client.request('scopes', {'frameId': frame['id']})['scopes']

        def variables(reference):
            return {value['name']: value for value in self.client.request(
                'variables', {'variablesReference': reference})['variables']}

        def shown(value):
            return (value['type'], value['value'])

        locals_ = variables(scopes[0]['variablesReference'])
        self.assertEqual(shown(locals_['letter']), ('char', "'\u00e9' U+00E9"))
        self.assertEqual(shown(locals_['smile']), ('char', "'\U0001F600' U+1F600"))
        self.assertEqual(shown(locals_['pair.0']), ('char', "'q' U+0071"))
        self.assertEqual(locals_['pair.1']['value'], '7')
        elements = variables(locals_['xs']['variablesReference'])
        self.assertEqual([shown(elements[name]) for name in ('[0]', '[1]')],
                         [('char', "'a' U+0061"), ('char', "'\U0001F600' U+1F600")])
        elements = variables(locals_['items']['variablesReference'])
        self.assertEqual(shown(elements['[1]']), ('char', "'b' U+0062"))
        rows = variables(locals_['grid']['variablesReference'])
        self.assertEqual(shown(variables(rows['[1]']['variablesReference'])['[0]']), ('char', "'c' U+0063"))
        record = variables(variables(locals_['marks']['variablesReference'])['[0]']['variablesReference'])
        self.assertEqual(shown(record['symbol']), ('char', "'m' U+006D"))
        self.assertEqual(shown(variables(locals_['pairs']['variablesReference'])['[0]']), ('tuple', "('p' U+0070, 2)"))
        initial = next(value for value in self.client.request(
            'variables', {'variablesReference': scopes[1]['variablesReference']})['variables']
            if value['name'].endswith('initial'))
        self.assertEqual(shown(initial), ('char', "'Z' U+005A"))

        def evaluate(expression, context='watch', success=True):
            return self.client.request('evaluate', {'frameId': frame['id'], 'expression': expression,
                                                    'context': context}, success=success)

        for context in ('watch', 'hover'):
            with self.subTest(context=context):
                watched = evaluate('letter', context)
                self.assertEqual((watched['result'], watched['type']), ("'\u00e9' U+00E9", 'char'))
                self.assertEqual(evaluate('box.letter', context)['result'], "'\u00e9' U+00E9")
                self.assertEqual((evaluate('xs[1]', context)['result'], evaluate('xs[1]', context)['type']),
                                 ("'\U0001F600' U+1F600", 'char'))
                self.assertEqual(evaluate('grid[1][1]', context)['result'], "'d' U+0064")
                self.assertEqual(evaluate('marks[0].symbol', context)['result'], "'m' U+006D")
        self.assertEqual(evaluate("letter == '\\u{E9}'")['result'], 'true')
        self.assertEqual(evaluate("smile > letter")['result'], 'true')
        self.assertEqual(evaluate("items[0] == xs[0]")['result'], 'true')

        self.client.request('continue', {'threadId': self.client.request('threads')['threads'][0]['id']})
        self.assertEqual(self.client.event('stopped')['reason'], 'breakpoint')
        frame = self.frame()
        locals_ = variables(self.client.request('scopes', {'frameId': frame['id']})['scopes'][0]['variablesReference'])
        self.assertEqual(shown(locals_['param']), ('char', "'a' U+0061"))
        self.assertEqual(shown(variables(locals_['xs']['variablesReference'])['[0]']), ('char', "'a' U+0061"))
        self.assertEqual(shown(locals_['mark']), ('char', "'\\u{202E}' U+202E"))
        self.assertEqual(shown(locals_['line']), ('char', "'\\n' U+000A"))
        self.assertEqual(shown(locals_['accent']), ('char', "'\\u{301}' U+0301"))
        self.assertEqual(shown(locals_['quote']), ('char', "'\\'' U+0027"))
        self.assertEqual(evaluate("param == 'a'")['result'], 'true')
        refused = evaluate('param == 97', success=False)
        self.assertIn("compares a char only with a char, not char with uint64", refused['message'])

    def test_an_image_of_an_unreleased_version_is_refused(self):
        # NVR 1.10 to 1.17 were never released (docs/runtime/NVR.md, Released
        # versions): the debugger refuses such an image at launch, as `run`
        # does, and a released one launches.
        path = self.source('released.nra', '''import Std.Program as program;
let App = module:program.Entry (
    export override let main = func(args: string[]) -> program.ExitCode {
        return program.ExitCode.Ok;
    };
);
''')
        image = self.root / 'released.nvr'
        subprocess.run([str(NEURA), 'build', str(path), '-o', str(image)], check=True, capture_output=True)
        data = image.read_bytes()
        for version in range(10, 18):
            stamped = self.root / f'unreleased-{version}.nvr'
            stamped.write_bytes(data[:6] + version.to_bytes(2, 'little') + data[8:])
            failed = self.client.request('launch', {'program': str(stamped), 'cwd': str(self.root)}, success=False)
            self.assertIn(f'format version 1.{version} was written by a development build of Neura 0.3.1',
                          failed['message'])
        self.launch(image)

    def test_char_names_of_an_older_image_are_plain_words(self):
        # Before NVR 1.15 a name ending in `.$char` marks nothing: the word
        # of an image that declares 1.14 shows as the uint32 it holds.
        source = '''import Std.Program as program;
let App = module:program.Entry (
    export override let main = func(args: string[]) -> program.ExitCode {
        let letter: char = '\\u{E9}';
        let code = letter as uint32;
        return if (code == 233) program.ExitCode.Ok else program.ExitCode.Failure;
    };
);
'''
        path = self.source('older.nra', source)
        image = self.root / 'older.nvr'
        subprocess.run([str(NEURA), 'build', '--no-optimize', str(path), '-o', str(image)], check=True,
                       capture_output=True)
        data = image.read_bytes()
        # NVR 1.18 marks char words in NAME; 1.10 to 1.17 were never
        # released and are refused, so the older image declares 1.9, the
        # last version 0.3.0 released, which the rest of this image fits.
        self.assertEqual(int.from_bytes(data[6:8], 'little'), 18)
        image.write_bytes(data[:6] + (9).to_bytes(2, 'little') + data[8:])
        self.launch(image)
        line = source.splitlines().index('        let code = letter as uint32;') + 1
        points = self.client.request('setBreakpoints', {'source': {'path': str(path)},
                                     'breakpoints': [{'line': line}]})
        self.assertTrue(points['breakpoints'][0]['verified'])
        self.client.request('configurationDone')
        self.assertEqual(self.client.event('stopped')['reason'], 'breakpoint')
        frame = self.frame()
        scopes = self.client.request('scopes', {'frameId': frame['id']})['scopes']
        letter = next(value for value in self.client.request(
            'variables', {'variablesReference': scopes[0]['variablesReference']})['variables']
            if value['name'] == 'letter')
        self.assertEqual((letter['type'], letter['value']), ('uint32', '233'))

    def test_reference_equality_follows_the_language(self):
        # `===` and `!==` compare two references by identity; `==` and `!=`
        # on them would call `equals`, which a debug expression does not
        # run, so they are refused with that reason, never answered by
        # identity (docs/lang/Types.md, Equality).
        source = '''import Std.Program as program;
let Key = class (export id: int) (
    export override let equals = func(other: class) -> bool => true;
);
let App = module:program.Entry (
    export override let main = func(args: string[]) -> program.ExitCode {
        let first = new Key(1);
        let second = new Key(2);
        let again = first;
        let n: int32 = 3;
        return if (first === again && first == second) program.ExitCode.Ok else program.ExitCode.Failure;
    };
);
'''
        path = self.source('identity.nra', source)
        self.launch(path)
        line = next(index for index, text in enumerate(source.splitlines(), 1) if text.lstrip().startswith('return if'))
        result = self.client.request('setBreakpoints', {'source': {'path': str(path)}, 'breakpoints': [{'line': line}]})
        self.assertTrue(result['breakpoints'][0]['verified'])
        self.client.request('configurationDone')
        self.assertEqual(self.client.event('stopped')['reason'], 'breakpoint')
        frame = self.frame()

        def evaluate(expression, success=True):
            return self.client.request('evaluate', {'frameId': frame['id'], 'expression': expression,
                                                    'context': 'watch'}, success=success)

        self.assertEqual(evaluate('first === again')['result'], 'true')
        self.assertEqual(evaluate('first === second')['result'], 'false')
        self.assertEqual(evaluate('first !== second')['result'], 'true')
        self.assertEqual(evaluate('first !== again')['result'], 'false')
        for expression in ('first == second', 'first != again'):
            refused = evaluate(expression, success=False)
            self.assertIn("calls 'equals', which a debug expression does not call", refused['message'])
        refused = evaluate('n === 3', success=False)
        self.assertIn("compares class and interface references only", refused['message'])
        self.assertEqual(evaluate('n == 3')['result'], 'true')

    def test_breakpoint_step_locals_condition_and_source(self):
        source = '''import Std.Program as program;
import Std.Io.Console as console;
let App = module:program.Entry (
    export override let main = func(args: string[]) -> program.ExitCode {
        let counter: int32 = 1;
        let values: int32[] = [3, 5];
        counter += 1;
        console.print_line("dap output");
        return program.ExitCode.Ok;
    };
);
'''
        path = self.source('main.nra', source)
        self.launch(path)
        result = self.client.request('setBreakpoints', {'source': {'path': str(path)},
            'breakpoints': [{'line': 7, 'condition': 'counter == 1'}]})
        self.assertTrue(result['breakpoints'][0]['verified'])
        self.client.request('configurationDone')
        self.assertEqual(self.client.event('stopped')['reason'], 'breakpoint')
        frame = self.frame()
        self.assertEqual(frame['line'], 7)
        # The adapter reports the generic form, C:/a/main.nra on Windows.
        self.assertEqual(pathlib.Path(frame['source']['path']), path)
        self.assertEqual(self.client.request('evaluate', {'frameId': frame['id'], 'expression': 'counter'})['result'], '1')
        self.assertEqual(self.client.request('evaluate', {'frameId': frame['id'], 'expression': 'counter < 2 && counter >= 1'})['result'], 'true')
        self.assertEqual(self.client.request('evaluate', {'frameId': frame['id'], 'expression': 'values[1]'})['result'], '5')
        self.assertEqual(self.client.request('evaluate', {'frameId': frame['id'], 'expression': 'false && values[999] == 0'})['result'], 'false')
        self.assertEqual(self.client.request('evaluate', {'frameId': frame['id'], 'expression': 'true || missing == 0'})['result'], 'true')
        self.assertEqual(self.client.request('evaluate', {'frameId': frame['id'], 'expression': 'false && missing.field[999] == 0 || true'})['result'], 'true')
        self.assertEqual(self.client.request('evaluate', {'frameId': frame['id'], 'expression': 'true || (false && missing.field[999] == 0)'})['result'], 'true')
        # A character literal is a `char` (docs/lang/Types.md, Characters),
        # shown as its character and code point; it compares by code point.
        character = self.client.request('evaluate', {'frameId': frame['id'], 'expression': "'A'"})
        self.assertEqual((character['result'], character['type']), ("'A' U+0041", 'char'))
        character = self.client.request('evaluate', {'frameId': frame['id'], 'expression': "'\\u{1F600}'"})
        self.assertEqual(character['result'], "'\U0001F600' U+1F600")
        # A watch compares a char only with a char, as the language does.
        self.assertEqual(self.client.request('evaluate', {'frameId': frame['id'], 'expression': "'\\u{1}' < '\\u{2}'"})['result'], 'true')
        self.client.request('evaluate', {'frameId': frame['id'], 'expression': "counter < '\\u{2}'"}, success=False)
        self.client.request('evaluate', {'frameId': frame['id'], 'expression': "'ab'"}, success=False)
        # So is a byte literal (docs/lang/CoreLanguage.md, Byte literals).
        byte = self.client.request('evaluate', {'frameId': frame['id'], 'expression': "b'A'"})
        self.assertEqual((byte['result'], byte['type']), ('65', 'uint8'))
        # The evaluator compares integer values whatever their types, so
        # only comparisons that the language accepts are asserted here.
        self.assertEqual(self.client.request('evaluate', {'frameId': frame['id'], 'expression': "b'\\x01' < b'\\x02' && b'\\n' == 10"})['result'], 'true')
        self.client.request('evaluate', {'frameId': frame['id'], 'expression': "b'\\u{41}'"}, success=False)
        self.client.request('evaluate', {'frameId': frame['id'], 'expression': 'false && (counter = 9)'}, success=False)
        self.client.request('evaluate', {'frameId': frame['id'], 'expression': 'counter = 9'}, success=False)
        self.client.request('evaluate', {'frameId': frame['id'], 'expression': 'counter()'}, success=False)
        scopes = self.client.request('scopes', {'frameId': frame['id']})['scopes']
        variables = self.client.request('variables', {'variablesReference': scopes[0]['variablesReference']})['variables']
        self.assertIn('counter', [item['name'] for item in variables])
        values = next(item for item in variables if item['name'] == 'values')
        children = self.client.request('variables', {'variablesReference': values['variablesReference']})['variables']
        self.assertEqual([child['value'] for child in children], ['3', '5'])
        content = self.client.request('source', {'sourceReference': frame['source']['sourceReference']})['content']
        self.assertEqual(content, source)
        self.client.request('next')
        self.assertEqual(self.client.event('stopped')['reason'], 'step')
        frame = self.frame()
        self.assertEqual(frame['line'], 8)
        self.assertEqual(self.client.request('evaluate', {'frameId': frame['id'], 'expression': 'counter'})['result'], '2')
        path.write_bytes((source + "\n// changed after compilation\n").encode('utf-8'))
        stale = self.client.request('setBreakpoints', {'source': {'path': str(path)}, 'breakpoints': [{'line': 7}]})
        self.assertFalse(stale['breakpoints'][0]['verified'])
        self.assertIn('changed since compilation', stale['breakpoints'][0]['message'])
        self.client.request('continue')
        self.assertEqual(self.client.event('exited')['exitCode'], 0)
        self.client.event('terminated')
        outputs = [e['body']['output'] for e in self.client.events if e.get('event') == 'output']
        self.assertIn('dap output\n', ''.join(outputs))
        self.assertFalse(self.capabilities['supportsStepBack'])

    def test_lists_show_as_list_t_and_watches_index_them(self):
        # The built-in list is shown as `List<T>` and an array as `T[]`
        # (docs/lang/Collections.md); a watch indexes a list, a list of
        # lists and an array of lists, and an index past the end fails.
        source = '''import Std.Program as program;
import Std.Io.Console as console;
let Node = class (export id: int);
let App = module:program.Entry (
    export override let main = func(args: string[]) -> program.ExitCode {
        let numbers: List<int32> = new([3, 5, 8]);
        let nodes: List<Node?> = new([new Node(1), nil]);
        let rows: List<List<string>> = new([new(["a"]), new(["b", "c"])]);
        let grid: List<int64>[] = [new([1]), new([2, 4])];
        console.print_line(numbers.length.to_string());
        return program.ExitCode.Ok;
    };
);
'''
        path = self.source('lists.nra', source)
        self.launch(path)
        line = source.splitlines().index('        console.print_line(numbers.length.to_string());') + 1
        points = self.client.request('setBreakpoints', {'source': {'path': str(path)}, 'breakpoints': [{'line': line}]})
        self.assertTrue(points['breakpoints'][0]['verified'])
        self.client.request('configurationDone')
        self.assertEqual(self.client.event('stopped')['reason'], 'breakpoint')
        frame = self.frame()

        def evaluate(expression, **options):
            return self.client.request('evaluate', {'frameId': frame['id'], 'expression': expression}, **options)

        scopes = self.client.request('scopes', {'frameId': frame['id']})['scopes']
        locals_ = {item['name']: item for item in
                   self.client.request('variables', {'variablesReference': scopes[0]['variablesReference']})['variables']}
        self.assertEqual(locals_['numbers']['type'], 'List<int32>')
        self.assertEqual(locals_['rows']['type'], 'List<List<string>>')
        self.assertEqual(locals_['grid']['type'], 'List<int64>[]')
        self.assertEqual(locals_['args']['type'], 'string[]')
        # A list of optional class references: the image names the element
        # by its kind only, one word that is nil when absent.
        self.assertEqual(locals_['nodes']['type'], 'List<object>')
        nodes = self.client.request('variables', {'variablesReference': locals_['nodes']['variablesReference']})
        self.assertEqual([child['value'] for child in nodes['variables']][1], 'nil')
        children = self.client.request('variables', {'variablesReference': locals_['numbers']['variablesReference']})
        self.assertEqual([child['value'] for child in children['variables']], ['3', '5', '8'])
        self.assertEqual((evaluate('numbers[2]')['result'], evaluate('numbers[2]')['type']), ('8', 'int32'))
        self.assertEqual(evaluate('rows[1]')['type'], 'List<string>')
        self.assertEqual(evaluate('rows[1][1]')['result'], '"c"')
        self.assertEqual(evaluate('grid[1][1]')['result'], '4')
        self.assertEqual(evaluate('numbers[1] < numbers[2] && rows.length == 2')['result'], 'true')
        evaluate('numbers[3]', success=False)
        self.client.request('continue')
        self.assertEqual(self.client.event('exited')['exitCode'], 0)
        self.client.event('terminated')

    def test_crlf_source_breakpoints_and_checksum(self):
        # W08: the compiler reads a CR LF file as LF, and the file is unchanged
        # since compilation while only its line endings differ from that text.
        source = '''import Std.Program as program;
import Std.Io.Console as console;
let App = module:program.Entry (
    export override let main = func(args: string[]) -> program.ExitCode {
        let counter: int32 = 1;
        counter += 1;
        console.print_line("crlf output");
        return program.ExitCode.Ok;
    };
);
'''
        path = self.root / 'crlf.nra'
        data = source.replace('\n', '\r\n').encode('utf-8')
        path.write_bytes(data)
        self.launch(path)
        result = self.client.request('setBreakpoints', {'source': {'path': str(path)}, 'breakpoints': [{'line': 6}]})
        self.assertTrue(result['breakpoints'][0]['verified'], result)
        self.assertEqual(result['breakpoints'][0]['line'], 6)
        self.assertNotIn('message', result['breakpoints'][0])
        self.client.request('configurationDone')
        self.assertEqual(self.client.event('stopped')['reason'], 'breakpoint')
        frame = self.frame()
        self.assertEqual(frame['line'], 6)
        self.assertEqual(self.client.request('evaluate', {'frameId': frame['id'], 'expression': 'counter'})['result'], '1')
        # The checksum is that of the file on disk; the snapshot is the
        # compiled text.
        self.assertEqual(frame['source']['checksums'],
                         [{'algorithm': 'SHA256', 'checksum': hashlib.sha256(data).hexdigest()}])
        content = self.client.request('source', {'sourceReference': frame['source']['sourceReference']})['content']
        self.assertEqual(content, source)
        path.write_bytes(data + b'// changed after compilation\r\n')
        stale = self.client.request('setBreakpoints', {'source': {'path': str(path)}, 'breakpoints': [{'line': 7}]})
        self.assertFalse(stale['breakpoints'][0]['verified'])
        self.assertIn('changed since compilation', stale['breakpoints'][0]['message'])
        self.client.request('continue')
        self.assertEqual(self.client.event('exited')['exitCode'], 0)
        self.client.event('terminated')

    def test_records_and_getters_show_raw_fields(self):
        # docs/design/Records030.md, Tooling: a record's fields are shown
        # raw, and in the variables view a field with a getter or a virtual
        # accessor shows its stored value; inspecting runs no getter,
        # override, adapter or to_string (the getter and the override would
        # print).
        path = self.source('records.nra', '''import Std.Io.Console as console;
import Std.Program as program;
const User = record (id: int64, name: string);
let Badge = class (
    export let label: string = "stored";
        | get: {
            console.print_line("getter ran");
            return "read " + label;
        };
);
let Shape = class (
    export let kind: string = "shape";
        | virtual get: kind;
);
let Circle = class: Shape (
    export override let kind: string;
        | override get: {
            console.print_line("override ran");
            return "circle of " + kind;
        };
);
let App = module:program.Entry (
    export override let main = func(args: string[]) -> program.ExitCode {
        let user = User(7 as int64, "ada");
        let badge = new Badge();
        let circle: Shape = new Circle();
        console.print_line(user.name);
        return program.ExitCode.Ok;
    };
);
''')
        self.launch(path)
        self.client.request('setBreakpoints', {'source': {'path': str(path)}, 'breakpoints': [{'line': 27}]})
        self.client.request('configurationDone')
        self.assertEqual(self.client.event('stopped')['reason'], 'breakpoint')
        frame = self.frame()
        scopes = self.client.request('scopes', {'frameId': frame['id']})['scopes']
        variables = {item['name']: item for item in self.client.request(
            'variables', {'variablesReference': scopes[0]['variablesReference']})['variables']}
        fields = lambda name: {item['name']: item['value'] for item in self.client.request(
            'variables', {'variablesReference': variables[name]['variablesReference']})['variables']}
        user = fields('user')
        self.assertEqual(user['id'], '7')
        self.assertIn('ada', user['name'])
        self.assertIn('stored', fields('badge')['label'])
        self.assertIn('shape', fields('circle')['kind'])
        # A watch expression calls no getter, and the storage behind one is
        # not the field's value, so reading such a field is refused.
        for expression in ('circle.kind', 'badge.label'):
            refused = self.client.request('evaluate', {'frameId': frame['id'], 'expression': expression},
                                          success=False)['message']
            self.assertIn('read through its getter', refused)
        self.client.request('continue')
        self.assertEqual(self.client.event('exited')['exitCode'], 0)
        self.client.event('terminated')
        outputs = ''.join(e['body']['output'] for e in self.client.events if e.get('event') == 'output')
        self.assertEqual(outputs, 'ada\n')

    def test_a_record_and_an_optional_record_show_their_components(self):
        # A record local, a T? of a record present and absent, a record in a
        # field and a nested record: the variables view and a watch show
        # the components, or nil, as the image's record descriptors give
        # them (docs/runtime/NVR.md, Record descriptors). A Spread? has its
        # record's words out of component order (a, b, then label), in a
        # local, a field and a component.
        path = self.source('values.nra', '''import Std.Io.Console as console;
import Std.Program as program;
const Point = record (x: int32, label: string);
const Line = record (from: Point, to: Point?);
const Spread = record (a: int32, label: string, b: int32);
const Outer = record (inner: Spread?, n: int32);
let Holder = class (
    export let point: Point = Point(5, "held");
    export let spread: Spread? = Spread(3, "far", 4);
    export let init = func { };
);
let App = module:program.Entry (
    export override let main = func(args: string[]) -> program.ExitCode {
        let point = Point(7, "ada");
        let some: Point? = Point(8, "bo");
        let none: Point? = nil;
        let line = Line(point, nil);
        let holder = new Holder();
        let spread: Spread? = Spread(1, "near", 2);
        let outer = Outer(spread, 9);
        console.print_line(point.label);
        return program.ExitCode.Ok;
    };
);
''')
        self.launch(path)
        self.client.request('setBreakpoints', {'source': {'path': str(path)}, 'breakpoints': [{'line': 22}]})
        self.client.request('configurationDone')
        self.assertEqual(self.client.event('stopped')['reason'], 'breakpoint')
        frame = self.frame()
        scopes = self.client.request('scopes', {'frameId': frame['id']})['scopes']
        variables = {item['name']: item for item in self.client.request(
            'variables', {'variablesReference': scopes[0]['variablesReference']})['variables']}
        children = lambda item: {child['name']: child for child in self.client.request(
            'variables', {'variablesReference': item['variablesReference']})['variables']}
        point = children(variables['point'])
        self.assertEqual(point['x']['value'], '7')
        self.assertIn('ada', point['label']['value'])
        self.assertEqual(variables['none']['value'], 'nil')
        self.assertEqual(variables['none']['variablesReference'], 0)
        # An `R?` is typed `R?`, present or absent, as every optional is.
        self.assertEqual((variables['point']['type'], variables['some']['type'], variables['none']['type']),
                         ('Point', 'Point?', 'Point?'))
        some = children(variables['some'])
        self.assertEqual(some['x']['value'], '8')
        self.assertIn('bo', some['label']['value'])
        line = children(variables['line'])
        self.assertEqual(children(line['from'])['x']['value'], '7')
        self.assertEqual((line['to']['value'], line['to']['type']), ('nil', 'Point?'))
        held = children(children(variables['holder'])['point'])
        self.assertEqual(held['x']['value'], '5')
        spread = children(variables['spread'])
        self.assertEqual((spread['a']['value'], spread['b']['value']), ('1', '2'))
        self.assertIn('near', spread['label']['value'])
        inner = children(children(variables['outer'])['inner'])
        self.assertEqual((inner['a']['value'], inner['b']['value']), ('1', '2'))
        far = children(children(variables['holder'])['spread'])
        self.assertEqual((far['a']['value'], far['b']['value']), ('3', '4'))
        self.assertIn('far', far['label']['value'])
        for expression, expected in (('point.x', '7'), ('some.x', '8'), ('line.from.x', '7'), ('holder.point.x', '5'),
                                     ('spread.b', '2'), ('outer.inner.b', '2'), ('outer.n', '9'),
                                     ('holder.spread.b', '4')):
            result = self.client.request('evaluate', {'frameId': frame['id'], 'expression': expression})
            self.assertEqual(result['result'], expected, expression)
        self.assertEqual(self.client.request('evaluate', {'frameId': frame['id'], 'expression': 'none'})['result'],
                         'nil')
        self.client.request('continue')
        self.assertEqual(self.client.event('exited')['exitCode'], 0)
        self.client.event('terminated')

    def test_a_list_element_of_a_record_type_shows_its_components(self):
        # A record in a list is shown as the record is in a local: one element
        # variable with the record's components as children, and `points[0].x`
        # evaluates to the component. The element is shown as words today.
        path = self.source('points.nra', '''import Std.Io.Console as console;
import Std.Program as program;
const Point = record (x: int32, label: string);
let App = module:program.Entry (
    export override let main = func(args: string[]) -> program.ExitCode {
        let points: List<Point> = new([Point(7, "ada"), Point(8, "bo")]);
        console.print_line(points[0].label);
        return program.ExitCode.Ok;
    };
);
''')
        self.launch(path)
        self.client.request('setBreakpoints', {'source': {'path': str(path)}, 'breakpoints': [{'line': 7}]})
        self.client.request('configurationDone')
        self.assertEqual(self.client.event('stopped')['reason'], 'breakpoint')
        frame = self.frame()
        scopes = self.client.request('scopes', {'frameId': frame['id']})['scopes']
        variables = {item['name']: item for item in self.client.request(
            'variables', {'variablesReference': scopes[0]['variablesReference']})['variables']}
        elements = self.client.request('variables', {'variablesReference': variables['points']['variablesReference']})['variables']
        self.assertEqual(len(elements), 2)
        self.assertNotEqual(elements[0]['variablesReference'], 0, elements[0])
        first = {child['name']: child for child in self.client.request(
            'variables', {'variablesReference': elements[0]['variablesReference']})['variables']}
        self.assertEqual(first['x']['value'], '7')
        self.assertIn('ada', first['label']['value'])
        result = self.client.request('evaluate', {'frameId': frame['id'], 'expression': 'points[1].x'})
        self.assertEqual(result['result'], '8')
        self.client.request('continue')
        self.assertEqual(self.client.event('exited')['exitCode'], 0)
        self.client.event('terminated')

    def test_an_optional_record_in_a_list_shows_nil_or_its_components(self):
        # A `Point?` element of a list: a present one is the record, shown
        # with its components as a record local is, and an absent one is
        # nil, in the variables view and in a watch.
        path = self.source('maybes.nra', '''import Std.Io.Console as console;
import Std.Program as program;
const Point = record (x: int32, label: string);
let App = module:program.Entry (
    export override let main = func(args: string[]) -> program.ExitCode {
        let maybes: List<Point?> = new([Point(7, "ada"), nil]);
        console.print_line(maybes.length.to_string());
        return program.ExitCode.Ok;
    };
);
''')
        self.launch(path)
        self.client.request('setBreakpoints', {'source': {'path': str(path)}, 'breakpoints': [{'line': 7}]})
        self.client.request('configurationDone')
        self.assertEqual(self.client.event('stopped')['reason'], 'breakpoint')
        frame = self.frame()
        scopes = self.client.request('scopes', {'frameId': frame['id']})['scopes']
        variables = {item['name']: item for item in self.client.request(
            'variables', {'variablesReference': scopes[0]['variablesReference']})['variables']}
        elements = self.client.request('variables', {'variablesReference': variables['maybes']['variablesReference']})['variables']
        self.assertEqual([(item['type'], item['value']) for item in elements],
                         [('Point?', 'Point(x: 7, label: "ada")'), ('Point?', 'nil')])
        self.assertEqual(elements[1]['variablesReference'], 0)
        first = {child['name']: child for child in self.client.request(
            'variables', {'variablesReference': elements[0]['variablesReference']})['variables']}
        self.assertEqual(first['x']['value'], '7')
        for expression, expected, typed in (('maybes[0].x', '7', 'int32'), ('maybes[0]', 'Point(x: 7, label: "ada")', 'Point?'),
                                            ('maybes[1]', 'nil', 'Point?')):
            result = self.client.request('evaluate', {'frameId': frame['id'], 'expression': expression})
            self.assertEqual((result['result'], result['type']), (expected, typed), expression)
        self.client.request('continue')
        self.assertEqual(self.client.event('exited')['exitCode'], 0)
        self.client.event('terminated')

    def test_private_namesakes_stop_in_the_class_that_declares_them(self):
        # docs/lang/Polymorphism.md, Private members: Base's call of its
        # private helper runs Base's helper on a Derived, so the stop is in
        # Base.helper, and Derived's own call stops in Derived.helper. The
        # object shows the field of each class.
        path = self.source('private.nra', '''import Std.Io.Console as console;
import Std.Program as program;
let Base = class (
    let count: int = 1;
    let helper = func() -> int {
        return count;
    };
    export let run = func() -> int => helper();
);
let Derived = class : Base (
    let count: int = 2;
    let helper = func() -> int {
        return count;
    };
    export let own = func() -> int => helper();
);
let App = module:program.Entry (
    export override let main = func(args: string[]) -> program.ExitCode {
        let item = new Derived();
        console.print_line(item.run().to_string() + " " + item.own().to_string());
        return program.ExitCode.Ok;
    };
);
''')
        self.launch(path)
        self.client.request('setBreakpoints', {'source': {'path': str(path)},
                                               'breakpoints': [{'line': 6}, {'line': 13}]})
        self.client.request('configurationDone')
        for name, line in (('Base.helper', 6), ('Derived.helper', 13)):
            self.assertEqual(self.client.event('stopped')['reason'], 'breakpoint')
            frame = self.frame()
            self.assertEqual((frame['name'], frame['line']), (name, line))
            scopes = self.client.request('scopes', {'frameId': frame['id']})['scopes']
            this = next(item for item in self.client.request(
                'variables', {'variablesReference': scopes[0]['variablesReference']})['variables']
                if item['name'] == 'this')
            counts = [item['value'] for item in self.client.request(
                'variables', {'variablesReference': this['variablesReference']})['variables']
                if item['name'] == 'count']
            self.assertEqual(counts, ['1', '2'])
            self.client.request('continue')
        self.assertEqual(self.client.event('exited')['exitCode'], 0)
        self.client.event('terminated')
        outputs = ''.join(e['body']['output'] for e in self.client.events if e.get('event') == 'output')
        self.assertEqual(outputs, '1 2\n')

    def test_a_released_hook_image_shows_policy_nils_from_raw_storage(self):
        # Class hooks were removed in 0.3.1; an image 0.3.0 wrote still runs
        # (tests/backend/released). It stops at the trap its last setter
        # raises, before the store, and inspection reads each policy word
        # from storage, twice, without running a hook.
        image = pathlib.Path(__file__).resolve().parents[1] / 'backend' / 'released' / 'hooks030.nvr'
        self.launch(image)
        self.client.request('configurationDone')
        self.assertEqual(self.client.event('stopped')['reason'], 'exception')
        thread = self.client.request('threads')['threads'][0]['id']
        self.assertIn('no Session is stored once sessions are closed',
                      self.client.request('exceptionInfo', {'threadId': thread})['description'])
        stack = self.client.request('stackTrace', {'threadId': thread})['stackFrames']
        main = next(frame for frame in stack if 'main' in frame['name'])
        for _ in range(2):
            for expression in ('box.item', 'global', 'list[0]'):
                with self.subTest(expression=expression):
                    result = self.client.request('evaluate', {'frameId': main['id'], 'expression': expression})
                    self.assertEqual(result['result'], 'nil (policy Session)')
        scopes = self.client.request('scopes', {'frameId': main['id']})['scopes']
        locals_ = self.client.request('variables', {'variablesReference': scopes[0]['variablesReference']})['variables']
        self.assertFalse(any(value['name'].endswith('.policy') for value in locals_))
        self.client.request('continue')
        self.assertEqual(self.client.event('exited')['exitCode'], 134)

    def test_any_reads_named_words_without_steps(self):
        source = r'''import Std.Program as program;
let counter: int = 0;
let Session = class (
    export let payload: int = 7;
);
let Box = class (
    export let first: int = 3;
    export let item: any? = nil;
    export let last_value: int = 5;
);
const one32 = func -> uint32 => 1;
const one64 = func -> uint64 => 1;
const blank = func -> string => "";
let Group = module (
    export let tag: uint32 = one32();
    export let bits: uint64 = one64();
    export let text: string = blank();
    export let reference: class? = nil;
);
let global: any? = nil;
let App = module:program.Entry (
    export override let main = func(args: string[]) -> program.ExitCode {
        let truth: any = true;
        let small: any = -128 as int8;
        let minimum: int64 = -9223372036854775808;
        let signed: any = minimum;
        let maximum: uint64 = 18446744073709551615;
        let unsigned: any = maximum;
        let half: any = float16.from_bits(32291);
        let brain: any = bfloat16.from_bits(32657);
        let negative_zero: any = float32.from_bits(2147483648);
        let nan: any = float64.from_bits(9221120237041090731);
        let letter: any = '\u{E9}';
        let smile: any = '\u{1F600}';
        let newline: any = '\n';
        let empty: any? = nil;
        let object: any = new Session();
        let materials: (uint32, uint64, string, class?) = (Group.tag, Group.bits, Group.text, Group.reference);
        let box: Box = new;
        box.item = object;
        global = "line\n\"quoted\"é";
        let items: List<any?> = new([truth, empty]);
        let checkpoint = counter;
        counter += 1;
        return if (counter == checkpoint + 1) program.ExitCode.Ok else program.ExitCode.Failure;
    };
);
'''
        path = self.source('any.nra', source)
        self.launch(path)
        line = source.splitlines().index('        counter += 1;') + 1
        points = self.client.request('setBreakpoints', {'source': {'path': str(path)},
                                     'breakpoints': [{'line': line}]})
        self.assertTrue(points['breakpoints'][0]['verified'])
        self.client.request('configurationDone')
        self.assertEqual(self.client.event('stopped')['reason'], 'breakpoint')
        frame = self.frame()

        def evaluate(expression):
            return self.client.request('evaluate', {'frameId': frame['id'], 'expression': expression})

        def children(reference, **paging):
            return self.client.request('variables', {'variablesReference': reference, **paging})['variables']

        before = int(evaluate('checkpoint')['result'])
        self.assertEqual(before, 0)
        self.assertEqual(int(evaluate('counter')['result']), before)
        scopes = self.client.request('scopes', {'frameId': frame['id']})['scopes']
        frames = children(scopes[0]['variablesReference'])
        locals_ = {value['name']: value for value in frames}
        expected = {
            'truth': 'any<bool> true',
            'small': 'any<int8> -128',
            'signed': 'any<int64> -9223372036854775808',
            'unsigned': 'any<uint64> 18446744073709551615',
            'half': 'any<float16> 0x7e23',
            'brain': 'any<bfloat16> 0x7f91',
            'negative_zero': 'any<float32> 0x80000000',
            'nan': 'any<float64> 0x7ff80000000000ab',
            'letter': "any<char> '\u00e9' U+00E9",
            'smile': "any<char> '\U0001F600' U+1F600",
            'newline': "any<char> '\\n' U+000A",
        }
        for name, value in expected.items():
            with self.subTest(name=name):
                self.assertEqual((locals_[name]['type'], locals_[name]['value']), ('any', value))
                watched = evaluate(name)
                self.assertEqual((watched['type'], watched['result']), ('any', value))
        # An absent `any?` is the optional's `nil`, not an `any` holding nil.
        self.assertEqual((locals_['empty']['type'], locals_['empty']['value']), ('any?', 'nil'))
        self.assertEqual((evaluate('empty')['type'], evaluate('empty')['result']), ('any?', 'nil'))
        self.assertFalse(any('.$any.tag' in name for name in locals_))
        self.assertEqual(locals_['materials.0']['type'], 'uint32')
        self.assertEqual(locals_['materials.1']['type'], 'uint64')
        self.assertNotIn('materials', locals_)

        globals_ = {value['name']: value for value in children(scopes[1]['variablesReference'])}
        global_text = r'any<string> "line\n\"quoted\"é"'
        self.assertEqual((globals_['global']['type'], globals_['global']['value']), ('any?', global_text))
        self.assertEqual(evaluate('global')['result'], global_text)
        self.assertNotIn('Group', globals_)
        group_start = list(globals_).index('Group.tag')
        self.assertEqual(list(globals_)[group_start:group_start + 3], ['Group.tag', 'Group.bits', 'Group.text'])
        # `class?` is one word, the reference itself; the image's OPTN record
        # for the global gives it the type `object?`, with no class name for a nil.
        for suffix, kind, value in [('tag', 'uint32', '1'), ('bits', 'uint64', '1'),
                                    ('text', 'string', '""'), ('reference', 'object?', 'nil')]:
            ordinary = globals_['Group.' + suffix]
            self.assertEqual((ordinary['type'], ordinary['value']), (kind, value))

        object_ = locals_['object']
        self.assertEqual(object_['type'], 'any')
        self.assertTrue(object_['value'].startswith('any<Session> object @'))
        self.assertEqual(children(object_['variablesReference'])[0]['value'], '7')
        box = locals_['box']
        fields = children(box['variablesReference'])
        self.assertEqual(box['namedVariables'], len(fields))
        self.assertEqual([field['name'] for field in fields], ['first', 'item', 'last_value'])
        self.assertEqual(children(box['variablesReference'], start=1, count=1)[0]['value'], object_['value'])
        self.assertEqual(evaluate('box.item')['result'], object_['value'])
        self.assertEqual(evaluate('box.item.payload')['result'], '7')
        self.assertEqual(locals_['items']['type'], 'List<tuple>')
        self.assertEqual(children(locals_['items']['variablesReference'])[0]['type'], 'tuple')
        self.assertEqual(evaluate('items[0]')['type'], 'tuple')
        self.assertEqual(int(evaluate('counter')['result']), before)
        self.assertEqual(self.frame()['line'], line)
        self.client.request('next')
        self.assertEqual(self.client.event('stopped')['reason'], 'step')
        frame = self.frame()
        self.assertEqual(frame['line'], line + 1)
        self.assertEqual(int(evaluate('counter')['result']), before + 1)
        self.client.request('continue')
        self.assertEqual(self.client.event('exited')['exitCode'], 0)
        self.client.event('terminated')

    def stop_at(self, name, source, marker):
        path = self.source(name, source)
        self.launch(path)
        line = source.splitlines().index(marker) + 1
        points = self.client.request('setBreakpoints', {'source': {'path': str(path)},
                                     'breakpoints': [{'line': line}]})
        self.assertTrue(points['breakpoints'][0]['verified'])
        self.client.request('configurationDone')
        self.assertEqual(self.client.event('stopped')['reason'], 'breakpoint')
        frame = self.frame()
        scopes = self.client.request('scopes', {'frameId': frame['id']})['scopes']
        return frame, scopes

    def variables(self, reference):
        return self.client.request('variables', {'variablesReference': reference})['variables']

    def walk(self, reference, path=''):
        """Every variable below `reference`, by its dotted path, expanded."""
        found = {}
        for value in self.variables(reference):
            name = path + value['name']
            found[name] = value
            if value['variablesReference']:
                found.update(self.walk(value['variablesReference'], name + '/'))
        return found

    def test_an_optional_is_one_variable_of_its_source_type(self):
        source = r'''import Std.Program as program;
let Item = class (
    export let n: int = 1;
);
let Pair = class (
    export let a: int? = 7,
    export let b: Item? = nil,
);
let Holder = class (
    export let before: int = 1;
    export let opt_int: int? = 3;
    export let opt_none: int? = nil;
    export let opt_item: Item? = nil;
    export let opt_any: any? = nil;
    export let item_twice: Item?? = nil;
    export let int_twice: int?? = 4 as int?;
    export let plain: Item = new Item();
    export let after: int = 5;
);
const Maybe = enum (
    Nothing,
    Some(int),
);
const Optional = enum (
    None,
    Some(int),
);
let Stats = module (
    export let count: int? = 8;
    export let owner: Item? = nil;
    export let wide: any? = nil;
);
let App = module:program.Entry (
    export override let main = func(args: string[]) -> program.ExitCode {
        let present: int? = 4;
        let absent: int? = nil;
        let some_item: Item? = new Item();
        let anything: any? = "text";
        let no_any: any? = nil;
        let twice: Item?? = new Item() as Item?;
        let int_twice: int?? = nil;
        let pair: Pair = new Pair();
        let holder: Holder = new Holder();
        let user_maybe: Maybe = Maybe.Some(5);
        let user_optional: Optional = Optional.Some(6);
        Stats.owner = new Item();
        Stats.wide = 9;
        let captured: int? = 11;
        let read = func -> int => captured ?? 0;
        let total = read() + (Stats.count ?? 0);
        let checkpoint = total;
        return program.ExitCode.Ok;
    };
);
'''
        frame, scopes = self.stop_at('optional.nra', source, '        let checkpoint = total;')
        locals_ = self.walk(scopes[0]['variablesReference'])
        globals_ = self.walk(scopes[1]['variablesReference'])

        def shown(table, name):
            return table[name]['type'], table[name]['value']

        # Locals: the present value as it would be shown, or nil.
        self.assertEqual(shown(locals_, 'present'), ('int32?', '4'))
        self.assertEqual(shown(locals_, 'absent'), ('int32?', 'nil'))
        self.assertEqual(shown(locals_, 'anything'), ('any?', 'any<string> "text"'))
        self.assertEqual(shown(locals_, 'no_any'), ('any?', 'nil'))
        self.assertEqual(shown(locals_, 'int_twice'), ('int32??', 'nil'))
        self.assertEqual(locals_['twice']['type'], 'Item??')
        self.assertTrue(locals_['twice']['value'].startswith('object @'))
        # A present class object expands to its fields, as a plain `C` does.
        self.assertEqual(locals_['twice/n']['value'], '1')
        self.assertEqual(locals_['some_item/n']['value'], '1')
        # A captured local, a header class's components, a class's fields.
        self.assertEqual(shown(locals_, 'read/$capture0'), ('int32?', '11'))
        self.assertEqual(shown(locals_, 'pair/a'), ('int32?', '7'))
        self.assertEqual(shown(locals_, 'pair/b'), ('object?', 'nil'))
        self.assertEqual(shown(locals_, 'holder/opt_int'), ('int32?', '3'))
        self.assertEqual(shown(locals_, 'holder/opt_none'), ('int32?', 'nil'))
        self.assertEqual(shown(locals_, 'holder/opt_item'), ('object?', 'nil'))
        self.assertEqual(shown(locals_, 'holder/opt_any'), ('any?', 'nil'))
        self.assertEqual(shown(locals_, 'holder/item_twice'), ('object??', 'nil'))
        self.assertEqual(shown(locals_, 'holder/int_twice'), ('int32??', '4'))
        self.assertEqual(locals_['holder/plain']['type'], 'Item')
        self.assertEqual([v['name'] for v in self.variables(locals_['holder']['variablesReference'])],
                         ['before', 'opt_int', 'opt_none', 'opt_item', 'opt_any', 'item_twice', 'int_twice',
                          'plain', 'after'])
        # Statics (a module's members), global optionals.
        self.assertEqual(shown(globals_, 'Stats.count'), ('int32?', '8'))
        self.assertEqual(shown(globals_, 'Stats.wide'), ('any?', 'any<int32> 9'))
        self.assertEqual(globals_['Stats.owner']['type'], 'Item?')
        self.assertTrue(globals_['Stats.owner']['value'].startswith('object @'))
        self.assertEqual(globals_['Stats.owner/n']['value'], '1')
        # A user enum is an enum whatever its name or variants: unfolded.
        for name, payload in (('user_maybe', '5'), ('user_optional', '6')):
            self.assertEqual(shown(locals_, name + '.tag'), ('uint32', '1'))
            self.assertEqual(shown(locals_, name + '.Some.0'), ('int32', payload))
            self.assertNotIn(name, locals_)
        # No other variable carries an optional's words.
        for table in (locals_, globals_):
            for name, value in table.items():
                with self.subTest(name=name):
                    if name.startswith('user_'):
                        continue
                    self.assertFalse(value['name'].endswith(('.tag', '.Some.0')), name)
                    self.assertNotIn('$optional', value['name'])
        # Watch expressions read the same folded values.
        for expression, expected in (('present', ('int32?', '4')), ('absent', ('int32?', 'nil')),
                                     ('anything', ('any?', 'any<string> "text"')),
                                     ('holder.opt_int', ('int32?', '3')), ('holder.opt_any', ('any?', 'nil'))):
            with self.subTest(expression=expression):
                result = self.client.request('evaluate', {'frameId': frame['id'], 'expression': expression})
                self.assertEqual((result['type'], result['result']), expected)
        # Variables are read only, so a folded one cannot be set either.
        self.assertFalse(self.capabilities.get('supportsSetVariable', False))
        self.client.request('setVariable', {'variablesReference': scopes[0]['variablesReference'],
                                            'name': 'present', 'value': '5'}, success=False)
        self.client.request('continue')
        self.assertEqual(self.client.event('exited')['exitCode'], 0)
        self.client.event('terminated')

    def test_an_optional_char_is_one_variable_shown_as_a_character(self):
        # A `char?` payload word is named `<name>.Some.0.$char` (NVR.md,
        # Names): the fold takes it as the one word it is, so the variable
        # is the character or nil, of type `char?`, as a local, a field and
        # a global, and under a second optional layer.
        source = r'''import Std.Program as program;
let Glyph = class (
    export let mark: char? = 'm';
    export let none: char? = nil;
);
let Marks = module (
    export let first: char? = 'f';
    export let missing: char? = nil;
);
let App = module:program.Entry (
    export override let main = func(args: string[]) -> program.ExitCode {
        let present: char? = 'A';
        let absent: char? = nil;
        let control: char? = '\n';
        let twice: char?? = 'B' as char?;
        let twice_inner_nil: char?? = nil as char? as char??;
        let letters: List<char> = new(['x', 'y']);
        let maybe_letters: List<char>? = letters;
        let held: any? = 'Z';
        let glyph = new Glyph();
        let checkpoint = Marks.first ?? 'q';
        return program.ExitCode.Ok;
    };
);
'''
        frame, scopes = self.stop_at('optional-char.nra', source, '        return program.ExitCode.Ok;')
        locals_ = self.walk(scopes[0]['variablesReference'])
        globals_ = self.walk(scopes[1]['variablesReference'])

        def shown(table, name):
            return table[name]['type'], table[name]['value']

        self.assertEqual(shown(locals_, 'present'), ('char?', "'A' U+0041"))
        self.assertEqual(shown(locals_, 'absent'), ('char?', 'nil'))
        self.assertEqual(shown(locals_, 'control'), ('char?', "'\\n' U+000A"))
        self.assertEqual(shown(locals_, 'twice'), ('char??', "'B' U+0042"))
        self.assertEqual(shown(locals_, 'twice_inner_nil')[0], 'char??')
        self.assertEqual(shown(locals_, 'held'), ('any?', "any<char> 'Z' U+005A"))
        self.assertEqual(shown(locals_, 'glyph/mark'), ('char?', "'m' U+006D"))
        self.assertEqual(shown(locals_, 'glyph/none'), ('char?', 'nil'))
        self.assertEqual(shown(globals_, 'Marks.first'), ('char?', "'f' U+0066"))
        self.assertEqual(shown(globals_, 'Marks.missing'), ('char?', 'nil'))
        self.assertEqual(shown(locals_, 'checkpoint'), ('char', "'f' U+0066"))
        # A list of characters, plain or optional, shows its elements as characters.
        self.assertEqual(shown(locals_, 'letters/[1]'), ('char', "'y' U+0079"))
        self.assertEqual(locals_['maybe_letters']['type'], 'List<char>?')
        self.assertEqual(shown(locals_, 'maybe_letters/[0]'), ('char', "'x' U+0078"))
        for table in (locals_, globals_):
            for name in table:
                with self.subTest(name=name):
                    self.assertNotIn('$char', name)
                    self.assertNotIn('$optional', name)
                    self.assertFalse(name.endswith(('.tag', '.Some.0')), name)
        for expression, expected in (('present', ('char?', "'A' U+0041")), ('absent', ('char?', 'nil')),
                                     ('glyph.mark', ('char?', "'m' U+006D")),
                                     ('twice', ('char??', "'B' U+0042")),
                                     ('held', ('any?', "any<char> 'Z' U+005A"))):
            with self.subTest(expression=expression):
                result = self.client.request('evaluate', {'frameId': frame['id'], 'expression': expression})
                self.assertEqual((result['type'], result['result']), expected)
        self.client.request('continue')
        self.assertEqual(self.client.event('exited')['exitCode'], 0)
        self.client.event('terminated')

    def test_an_optional_before_it_is_assigned_is_uninitialized_not_split(self):
        source = r'''import Std.Program as program;
let App = module:program.Entry (
    export override let main = func(args: string[]) -> program.ExitCode {
        let early = 1;
        let later: int? = 4;
        let wide: any? = "x";
        let total = (later ?? 0) + early + (if (wide == nil) 0 else 1);
        return if (total == 6) program.ExitCode.Ok else program.ExitCode.Failure;
    };
);
'''
        _, scopes = self.stop_at('early.nra', source, '        let early = 1;')
        locals_ = {v['name']: v for v in self.variables(scopes[0]['variablesReference'])}
        for name in ('later', 'wide'):
            with self.subTest(name=name):
                self.assertEqual(locals_[name]['value'], '<uninitialized>')
        self.assertFalse(any(name.endswith(('.tag', '.Some.0')) for name in locals_))
        self.client.request('continue')
        self.assertEqual(self.client.event('exited')['exitCode'], 0)
        self.client.event('terminated')

    def test_some_nil_is_not_none_for_a_doubly_optional_class(self):
        source = r'''import Std.Program as program;
let Item = class (
    export let n: int = 1;
);
let Holder = class (
    export let held: Item?? = (nil as Item?);
    export let absent: Item?? = nil;
    export let any_held: class?? = (nil as class?);
    export let any_absent: class?? = nil;
);
let App = module:program.Entry (
    export override let main = func(args: string[]) -> program.ExitCode {
        let some_nil: Item?? = (nil as Item?);
        let none: Item?? = nil;
        let some_item: Item?? = (new Item() as Item?);
        let root_some_nil: class?? = (nil as class?);
        let root_none: class?? = nil;
        let root_item: class?? = (new Item() as class?);
        let holder: Holder = new Holder();
        let checkpoint = 1;
        return program.ExitCode.Ok;
    };
);
'''
        _, scopes = self.stop_at('somenil.nra', source, '        let checkpoint = 1;')
        found = self.walk(scopes[0]['variablesReference'])
        # Present and holding an absent `C?`: shown as present, never as `nil`.
        self.assertEqual((found['some_nil']['type'], found['some_nil']['value']), ('object??', 'Some(nil)'))
        self.assertEqual((found['holder/held']['type'], found['holder/held']['value']), ('object??', 'Some(nil)'))
        # Absent: `nil`, with the type of the reference word the image records.
        self.assertEqual((found['none']['type'], found['none']['value']), ('object??', 'nil'))
        self.assertEqual((found['holder/absent']['type'], found['holder/absent']['value']), ('object??', 'nil'))
        # The umbrella `class` is a compiler-made class, not a function value.
        for name in ('root_some_nil', 'holder/any_held'):
            self.assertEqual((found[name]['type'], found[name]['value']), ('object??', 'Some(nil)'))
        for name in ('root_none', 'holder/any_absent'):
            self.assertEqual((found[name]['type'], found[name]['value']), ('object??', 'nil'))
        self.assertTrue(found['root_item']['type'].endswith('??'))
        self.assertEqual(found['some_item']['type'], 'Item??')
        self.assertEqual(found['some_item/n']['value'], '1')
        self.client.request('continue')
        self.assertEqual(self.client.event('exited')['exitCode'], 0)
        self.client.event('terminated')

    def test_a_nil_optional_function_shows_one_layer(self):
        source = r'''import Std.Program as program;
let App = module:program.Entry (
    export override let main = func(args: string[]) -> program.ExitCode {
        let callback: (func(int) -> int)? = nil;
        let doubled: (func(int) -> int)? = func(x: int) -> int => x * 2;
        let checkpoint = 1;
        return program.ExitCode.Ok;
    };
);
'''
        _, scopes = self.stop_at('callback.nra', source, '        let checkpoint = 1;')
        locals_ = {v['name']: v for v in self.variables(scopes[0]['variablesReference'])}
        self.assertEqual((locals_['callback']['type'], locals_['callback']['value']), ('func?', 'nil'))
        self.assertTrue(locals_['doubled']['type'].endswith('?'))
        self.assertFalse(locals_['doubled']['type'].endswith('??'))
        self.client.request('continue')
        self.assertEqual(self.client.event('exited')['exitCode'], 0)
        self.client.event('terminated')

    def test_an_optional_in_a_list_or_array_is_an_unnamed_aggregate_today(self):
        # A limit, pinned so that a later fix shows up as a change here: the
        # image does not name the element's type, so the element is the raw
        # aggregate of its tag word and payload word.
        source = r'''import Std.Program as program;
const Color = enum (
    Red,
    Mix(int, int),
);
let App = module:program.Entry (
    export override let main = func(args: string[]) -> program.ExitCode {
        let items: List<int?> = new([1, nil]);
        let numbers: int?[] = [2, nil];
        let pair: (int, int)? = (3, 4);
        let color: Color? = Color.Mix(1, 2);
        let checkpoint = 1;
        return program.ExitCode.Ok;
    };
);
'''
        _, scopes = self.stop_at('elements.nra', source, '        let checkpoint = 1;')
        found = self.walk(scopes[0]['variablesReference'])
        self.assertEqual(found['items']['type'], 'List<tuple>')
        self.assertEqual([(found['items/' + name]['type'], found['items/' + name]['value'])
                          for name in ('[0]', '[1]')], [('tuple', '(1, 1)'), ('tuple', '(0, 0)')])
        self.assertEqual(found['numbers']['type'], 'tuple[]')
        self.assertEqual([found['numbers/' + name]['value'] for name in ('[0]', '[1]')], ['(1, 2)', '(0, 0)'])
        # The non-optional forms are `enum` and `tuple`; the optional keeps its mark.
        self.assertEqual((found['pair']['type'], found['pair']['value']), ('tuple?', '(3, 4)'))
        self.assertEqual(found['color']['type'], 'enum?')
        self.client.request('continue')
        self.assertEqual(self.client.event('exited')['exitCode'], 0)
        self.client.event('terminated')

    def test_file_level_globals_of_every_kind_are_listed(self):
        source = r'''import Std.Program as program;
let FileLet: int = 5;
const FileConst: int = 6;
last FileLast: int = 7;
let FileOpt: int? = 8;
const FileOptConst: int? = nil;
let Unused: int = 9;
let Mod = module (
    export let a: int = 1;
    export const b: int = 2;
    export last c: int = 3;
    export let d: int? = 4;
);
let App = module:program.Entry (
    export override let main = func(args: string[]) -> program.ExitCode {
        FileLet += 1;
        let total = FileLet + FileConst + FileLast + (FileOpt ?? 0) + (FileOptConst ?? 0) + Mod.a + Mod.b + Mod.c + (Mod.d ?? 0);
        let checkpoint = total;
        return program.ExitCode.Ok;
    };
);
'''
        _, scopes = self.stop_at('globals.nra', source, '        let checkpoint = total;')
        globals_ = {v['name']: (v['type'], v['value']) for v in self.variables(scopes[1]['variablesReference'])}
        self.assertEqual(globals_, {
            'FileLet': ('int32', '6'), 'FileConst': ('int32', '6'), 'FileLast': ('int32', '7'),
            'FileOpt': ('int32?', '8'), 'FileOptConst': ('int32?', 'nil'),
            'Mod.a': ('int32', '1'), 'Mod.b': ('int32', '2'), 'Mod.c': ('int32', '3'), 'Mod.d': ('int32?', '4')})
        # The converter makes a global only where code uses it, so `Unused`
        # is not in the image, as in the release compiler's.
        self.assertNotIn('Unused', globals_)
        self.client.request('continue')
        self.assertEqual(self.client.event('exited')['exitCode'], 0)
        self.client.event('terminated')

    def test_any_prebuilt_artifacts_with_marked_legacy_and_missing_names(self):
        source = '''import Std.Program as program;
import Std.Io.Console as console;
let erased: any = 42;
let App = module:program.Entry (
    export override let main = func(args: string[]) -> program.ExitCode {
        console.print_line("entry");
        return program.ExitCode.Ok;
    };
);
'''
        path = self.source('artifact.nra', source)
        artifact = self.root / 'original.nvr'
        subprocess.run([NEURA, 'build', '--no-optimize', path, '-o', artifact], check=True, cwd=self.root)
        assembly = subprocess.check_output([NEURA, 'disassemble', artifact], text=True, cwd=self.root)
        prefix = 'section "NAME" '
        record = next(line for line in assembly.splitlines() if line.startswith(prefix))
        names = bytes.fromhex(record.removeprefix(prefix))
        marked_name = b'erased.$any.tag'
        legacy_name = b'erased.tag'
        marked = len(marked_name).to_bytes(4, 'little') + marked_name
        self.assertEqual(names.count(marked), 1)
        legacy = len(legacy_name).to_bytes(4, 'little') + legacy_name
        legacy_text = assembly.replace(record, prefix + names.replace(marked, legacy).hex())
        unmarked_path = self.source('legacy-name.nvra', legacy_text)
        unmarked = self.root / 'legacy-name.nvr'
        subprocess.run([NEURA, 'assemble', unmarked_path, '-o', unmarked], check=True, cwd=self.root)
        stripped_text = assembly.replace(record + '\n', '')
        stripped = self.root / 'without-name.nvr'
        stripped_path = self.source('without-name.nvra', stripped_text)
        subprocess.run([NEURA, 'assemble', stripped_path, '-o', stripped], check=True, cwd=self.root)

        for image, mode in [(artifact, 'marked'), (unmarked, 'legacy'), (stripped, 'stripped')]:
            with self.subTest(mode=mode):
                client = Client()
                try:
                    client.request('initialize', {'adapterID': 'neura', 'linesStartAt1': True, 'columnsStartAt1': True})
                    client.request('launch', {'program': str(image), 'cwd': str(self.root)})
                    client.event('initialized')
                    points = client.request('setBreakpoints', {'source': {'path': str(path)}, 'breakpoints': [{'line': 6}]})
                    self.assertTrue(points['breakpoints'][0]['verified'])
                    client.request('configurationDone')
                    self.assertEqual(client.event('stopped')['reason'], 'breakpoint')
                    thread = client.request('threads')['threads'][0]
                    frame = client.request('stackTrace', {'threadId': thread['id']})['stackFrames'][0]
                    scopes = client.request('scopes', {'frameId': frame['id']})['scopes']
                    variables = client.request('variables', {'variablesReference': scopes[1]['variablesReference']})['variables']
                    if mode == 'marked':
                        variable = next(value for value in variables if value['name'] == 'erased')
                        self.assertEqual((variable['type'], variable['value']), ('any', 'any<int32> 42'))
                    elif mode == 'legacy':
                        values = {value['name']: value for value in variables}
                        self.assertNotIn('erased', values)
                        self.assertEqual(values['erased.tag']['type'], 'uint32')
                        self.assertEqual(values['erased.bits']['value'], '42')
                    else:
                        self.assertTrue(all(value['name'].startswith('global ') for value in variables))
                        self.assertIn(('uint64', '42'), [(value['type'], value['value']) for value in variables])
                    client.request('continue')
                    self.assertEqual(client.event('exited')['exitCode'], 0)
                    client.event('terminated')
                finally:
                    client.close()

    def test_breakpoint_in_a_startup_block_stops_before_main(self):
        source = '''import Std.Program as program;
import Std.Io.Console as console;
let first = 4;
static scope {
    let doubled = first * 2;
    console.print_line("startup " + doubled.to_string());
}
let App = module:program.Entry (
    export override let main = func(args: string[]) -> program.ExitCode {
        console.print_line("main");
        return program.ExitCode.Ok;
    };
);
'''
        path = self.source('startup.nra', source)
        self.launch(path)
        result = self.client.request('setBreakpoints', {'source': {'path': str(path)}, 'breakpoints': [{'line': 6}]})
        self.assertTrue(result['breakpoints'][0]['verified'])
        self.client.request('configurationDone')
        self.assertEqual(self.client.event('stopped')['reason'], 'breakpoint')
        frame = self.frame()
        self.assertEqual(frame['line'], 6)
        self.assertEqual(self.client.request('evaluate', {'frameId': frame['id'], 'expression': 'doubled'})['result'], '8')
        outputs = [e['body']['output'] for e in self.client.events if e.get('event') == 'output']
        self.assertNotIn('main\n', ''.join(outputs))
        # A line stops once at each of its statement positions; the block itself runs once.
        while True:
            self.client.request('continue')
            message = self.client.next()
            while message.get('event') not in ('stopped', 'exited'):
                self.client.events.append(message)
                message = self.client.next()
            if message['event'] == 'exited':
                break
            self.assertEqual(self.frame()['line'], 6)
        self.assertEqual(message['body']['exitCode'], 0)
        self.client.event('terminated')
        outputs = [e['body']['output'] for e in self.client.events if e.get('event') == 'output']
        self.assertEqual(''.join(outputs).count('startup 8\n'), 1)
        self.assertIn('main\n', ''.join(outputs))

    def test_generator_state_and_cleanup_stops(self):
        # docs/design/Lifetime030.md, Tooling: a suspended generator is shown
        # by its source names with its flags, inspecting it advances nothing,
        # and a cleanup stops at its `defer` and at the closing brace of its
        # `using` block.
        source = """import Std.Io.Console as console;
import Std.Io.Closeable as closeable;
import Std.Program as program;
import * from Std.Core.Result;
import * from Std.Core.Unit;
let Resource = class implements closeable.Closeable (
    export let close = func -> Result<Unit> => Result<Unit>.Ok(Unit.Value);
);
let App = module:program.Entry (
    let squares = iterator(count: int) -> int {
        for (let index = 0; index < count; index++) {
            let square = index * index;
            yield square;
        }
    };
    let used = func() -> Result<int> {
        using (const source = new Resource()) {
            let label = "deferred";
            defer console.print_line(label);
            console.print_line("body");
        }
        return Result<int>.Ok(1);
    };
    export override let main = func(args: string[]) -> program.ExitCode {
        let items = squares(3).iterator();
        console.print_line(items.next().to_string());
        console.print_line(items.next().to_string());
        let outcome = used();
        return program.ExitCode.Ok;
    };
);
"""
        path = self.source('generator.nra', source)
        self.launch(path)
        lines = [13, 19, 20, 21]
        result = self.client.request('setBreakpoints', {'source': {'path': str(path)},
                                                        'breakpoints': [{'line': line} for line in lines]})
        self.assertTrue(all(item['verified'] for item in result['breakpoints']))
        self.client.request('configurationDone')
        stops = []
        for _ in range(6):
            self.assertEqual(self.client.event('stopped')['reason'], 'breakpoint')
            frame = self.frame()
            stops.append(frame['line'])
            if frame['line'] == 13 and len(stops) == 2:
                self.assertIn('$resume', frame['name'])
                scopes = self.client.request('scopes', {'frameId': frame['id']})['scopes']
                variables = self.client.request('variables', {'variablesReference': scopes[0]['variablesReference']})['variables']
                state = next(item for item in variables if item['name'] == 'this')
                fields = {item['name']: item['value'] for item in self.client.request(
                    'variables', {'variablesReference': state['variablesReference']})['variables']}
                self.assertEqual(fields['count'], '3')
                self.assertEqual(fields['index'], '1')
                self.assertEqual(fields['square'], '1')
                self.assertEqual(fields['$running'], 'true')
                self.assertEqual(fields['$buffered'], 'false')
            self.client.request('continue')
        # The yield twice; the defer when it saves its argument, then the
        # body, then the deferred call when the block is left; then the
        # closing brace of the `using` block, where it closes, once: the
        # return from `close` is no new visit of the line.
        self.assertEqual(stops, [13, 13, 19, 20, 19, 21])
        self.assertEqual(self.client.event('exited')['exitCode'], 0)
        self.client.event('terminated')
        outputs = ''.join(e['body']['output'] for e in self.client.events if e.get('event') == 'output')
        self.assertEqual(outputs, '0\n1\nbody\ndeferred\n')

    def test_condition_reads_a_generator_local_moved_into_its_state(self):
        # docs/design/Lifetime030.md, Tooling: a local whose scope contains a
        # `yield` lives in the generator's state, and a condition or an
        # evaluation in the `$resume` frame reads it by its source name.
        path = self.source('moved.nra', """import Std.Io.Console as console;
import Std.Program as program;
let App = module:program.Entry (
    let squares = iterator(count: int) -> int {
        for (let index = 0; index < count; index++) {
            let square = index * index;
            yield square;
        }
    };
    export override let main = func(args: string[]) -> program.ExitCode {
        for (let value in squares(5)) {
            console.print_line(value.to_string());
        }
        return program.ExitCode.Ok;
    };
);
""")
        self.launch(path)
        result = self.client.request('setBreakpoints', {'source': {'path': str(path)},
                                                        'breakpoints': [{'line': 7, 'condition': 'square == 9'}]})
        self.assertTrue(result['breakpoints'][0]['verified'])
        self.client.request('configurationDone')
        self.assertEqual(self.client.event('stopped')['reason'], 'breakpoint')
        frame = self.frame()
        self.assertIn('$resume', frame['name'])
        evaluate = lambda text: self.client.request('evaluate', {'frameId': frame['id'], 'expression': text})['result']
        self.assertEqual(evaluate('square'), '9')
        self.assertEqual(evaluate('index'), '3')
        self.assertEqual(evaluate('index == 3 && square > 4'), 'true')
        self.client.request('evaluate', {'frameId': frame['id'], 'expression': 'missing'}, success=False)
        self.client.request('continue')
        self.assertEqual(self.client.event('exited')['exitCode'], 0)
        self.client.event('terminated')
        outputs = ''.join(e['body']['output'] for e in self.client.events if e.get('event') == 'output')
        self.assertEqual(outputs, '0\n1\n4\n9\n16\n')

    def test_pending_breakpoint_keeps_id_and_condition_short_circuits(self):
        path = self.source('pending.nra', """import Std.Program as program;
let App = module:program.Entry (
    export override let main = func(args: string[]) -> program.ExitCode {
        let counter: int32 = 1;
        counter += 1;
        return program.ExitCode.Ok;
    };
);
""")
        pending = self.client.request('setBreakpoints', {'source': {'path': str(path)},
            'breakpoints': [{'line': 5, 'condition': 'counter == 1 && (true || missing.field[999] == 0)'}]})
        original_id = pending['breakpoints'][0]['id']
        self.assertFalse(pending['breakpoints'][0]['verified'])
        self.launch(path)
        changed = self.client.event('breakpoint')
        self.assertEqual(changed['reason'], 'changed')
        self.assertEqual(changed['breakpoint']['id'], original_id)
        self.assertTrue(changed['breakpoint']['verified'])
        self.client.request('configurationDone')
        stopped = self.client.event('stopped')
        self.assertEqual(stopped['reason'], 'breakpoint')
        self.assertEqual(stopped['hitBreakpointIds'], [original_id])
        self.assertNotIn('description', stopped)
        self.client.request('continue')
        self.assertEqual(self.client.event('exited')['exitCode'], 0)
        self.client.event('terminated')

    def test_breakpoint_locations_use_utf16_columns(self):
        source = """import Std.Program as program;
import Std.Io.Console as console;
let App = module:program.Entry (
    export override let main = func(args: string[]) -> program.ExitCode {
        console.print_line("😀"); let marker: int32 = 1;
        return program.ExitCode.Ok;
    };
);
"""
        path = self.source('unicode.nra', source)
        self.launch(path)
        line = source.splitlines()[4]
        prefix = line[:line.index('let marker')]
        expected = len(prefix.encode('utf-16-le')) // 2 + 1
        self.assertNotEqual(expected, len(prefix) + 1)
        locations = self.client.request('breakpointLocations', {'source': {'path': str(path)}, 'line': 5, 'endLine': 5})
        self.assertIn(expected, [item['column'] for item in locations['breakpoints']])

    def test_one_selected_test_and_stable_workspace_identity(self):
        path = self.source('suite.nra', '''let Suite = module (
    export let test_one = func { let count: int32 = 3; };
    export let test_two = func { let fail: int32 = 1 / 0; };
);
''')
        self.launch(path, testFiles=[str(path)], testFilter='suite.nra::Suite.test_one',
                    workspaceRoot=str(self.root))
        self.client.request('configurationDone')
        self.assertEqual(self.client.event('exited')['exitCode'], 0)
        self.client.event('terminated')

    def test_recursive_enum_launches_and_stops(self):
        # The debugger builds through its own pipeline (src/tooling/debug.cpp),
        # which boxes a recursive enum's payloads as `neura build` does
        # (docs/lang/Types.md, "Recursive enums").
        source = """import Std.Program as program;
import Std.Io.Console as console;
const Tree = enum (Leaf(int), Node(Tree, Tree));
const sum = func(tree: Tree) -> int => match (tree) {
    Tree.Leaf(value) => value,
    Tree.Node(left, right) => sum(left) + sum(right),
};
let App = module:program.Entry (
    export override let main = func(args: string[]) -> program.ExitCode {
        let tree = Tree.Node(Tree.Leaf(1), Tree.Node(Tree.Leaf(2), Tree.Leaf(3)));
        let total = sum(tree);
        let doubled = total * 2;
        console.print_line(doubled.to_string() + " " + tree.to_string());
        return program.ExitCode.Ok;
    };
);
"""
        path = self.source('tree.nra', source)
        self.launch(path)
        result = self.client.request('setBreakpoints', {'source': {'path': str(path)}, 'breakpoints': [{'line': 12}]})
        self.assertTrue(result['breakpoints'][0]['verified'])
        self.client.request('configurationDone')
        self.assertEqual(self.client.event('stopped')['reason'], 'breakpoint')
        frame = self.frame()
        self.assertEqual(frame['line'], 12)
        self.assertEqual(self.client.request('evaluate', {'frameId': frame['id'], 'expression': 'total'})['result'], '6')
        self.client.request('continue')
        self.assertEqual(self.client.event('exited')['exitCode'], 0)
        self.client.event('terminated')
        outputs = [e['body']['output'] for e in self.client.events if e.get('event') == 'output']
        self.assertIn('12 Node(Leaf(1), Node(Leaf(2), Leaf(3)))\n', ''.join(outputs))

    VALUE_MEMBERS = """import Std.Program as program;
import Std.Io.Console as console;
const Tree = enum (Leaf(int), Node(Tree, Tree));
const Flat = enum (Leaf(int), Pair(int, int));
const sum = func(tree: Tree) -> int => match (tree) {
    Tree.Leaf(value) => value,
    Tree.Node(left, right) => sum(left) + sum(right),
};
const show = func(flat: Flat) -> string => flat.to_string();
let App = module:program.Entry (
    export override let main = func(args: string[]) -> program.ExitCode {
        let tree = Tree.Node(Tree.Leaf(1), Tree.Node(Tree.Leaf(2), Tree.Leaf(3)));
        let flat = Flat.Pair(2, 3);
        let pair: (int, string) = (4, "x");
        let items = [tree, tree];
        console.print_line(tree.to_string() + " " + (tree.equals(tree)).to_string() + " " + (tree.hash_code() == tree.hash_code()).to_string());
        console.print_line(show(flat) + " " + (flat.equals(flat)).to_string());
        console.print_line(pair.to_string() + " " + (pair.equals(pair)).to_string());
        console.print_line(items.to_string());
        let both = sum(tree) + sum(tree);
        for (let i in 0 .. 3) {
            console.print_line(flat.to_string());
        }
        console.print_line(both.to_string());
        return program.ExitCode.Ok;
    };
);
"""

    def stop_lines(self, path, lines):
        self.launch(path)
        self.client.request('setBreakpoints', {'source': {'path': str(path)},
                                               'breakpoints': [{'line': line} for line in lines]})
        self.client.request('configurationDone')
        stops = []
        while True:
            message = self.client.next()
            self.client.events.append(message)
            if message.get('event') == 'exited':
                self.assertEqual(message['body']['exitCode'], 0)
                return stops
            if message.get('event') == 'stopped':
                self.assertEqual(message['body']['reason'], 'breakpoint')
                stops.append(self.frame()['line'])
                self.assertLess(len(stops), 50, stops)
                self.client.request('continue')

    def test_a_line_stops_once_per_visit_through_value_members(self):
        # A breakpoint stops once each time a frame of user code reaches its
        # line. The generated equals, hash_code and to_string of an enum, a
        # recursive enum, a tuple and a list (line 16 to 19), and the user
        # calls the line makes (line 20), are not new visits of it; a loop body
        # is visited once per iteration (line 22). Flat's generated members are
        # first asked for on line 17, and the calls on line 22 do not stop
        # there.
        path = self.source('members.nra', self.VALUE_MEMBERS)
        self.assertEqual(self.stop_lines(path, [16, 17, 18, 19, 20, 22, 24]), [16, 17, 18, 19, 20, 22, 22, 22, 24])
        outputs = ''.join(e['body']['output'] for e in self.client.events if e.get('event') == 'output')
        self.assertIn('Node(Leaf(1), Node(Leaf(2), Leaf(3))) true true\nPair(2, 3) true\n(4, x) true\n', outputs)

    MULTIPLE = """import Std.Program as program;
import Std.Io.Console as console;
let fa, fb = 10, 20;
let Box = class (
    export let v: int = 0;
);
let App = module:program.Entry (
    export override let main = func(args: string[]) -> program.ExitCode {
        let a, b = 1, 2;
        let xs: List<int> = new([1, 2, 3]);
        let box: Box = new;
        a, b = b, a;
        xs[a], box.v = xs[b], a + b;
        let c, d = (a, b);
        console.print_line($"{a} {b} {c} {d} {xs[2]} {box.v} {fa} {fb}");
        return program.ExitCode.Ok;
    };
);
"""

    def test_multiple_declarations_and_assignments_step_once_and_hide_temporaries(self):
        # A multiple declaration or assignment is one line to step over, and
        # its temporaries ($value, $place, $tuple) are in no variables view.
        path = self.source('multiple.nra', self.MULTIPLE)
        self.launch(path)
        self.client.request('setBreakpoints', {'source': {'path': str(path)}, 'breakpoints': [{'line': 9}]})
        self.client.request('configurationDone')
        self.assertEqual(self.client.event('stopped')['reason'], 'breakpoint')
        lines = []
        while True:
            frame = self.frame()
            lines.append(frame['line'])
            for scope in self.client.request('scopes', {'frameId': frame['id']})['scopes']:
                variables = self.client.request('variables', {'variablesReference': scope['variablesReference']})
                names = [variable['name'] for variable in variables['variables']]
                self.assertFalse([name for name in names if name.startswith('$')], (frame['line'], names))
                if scope['name'] == 'Locals':
                    self.assertEqual(names, ['args', 'a', 'b', 'xs', 'box', 'c', 'd'])
            if frame['line'] >= 15:
                break
            self.client.request('next', {'threadId': self.client.request('threads')['threads'][0]['id']})
            self.client.event('stopped')
        self.assertEqual(lines, [9, 10, 11, 12, 13, 14, 15])
        locals_reference = next(scope for scope in self.client.request('scopes', {'frameId': self.frame()['id']})
                                ['scopes'] if scope['name'] == 'Locals')['variablesReference']
        values = {variable['name']: variable['value'] for variable in
                  self.client.request('variables', {'variablesReference': locals_reference})['variables']}
        self.assertEqual([values[name] for name in ('a', 'b', 'c', 'd')], ['2', '1', '2', '1'])

    def test_a_break_or_continue_line_stops_where_it_is(self):
        # The debugger's build keeps a block that holds only a `break` or a
        # `continue`, so a breakpoint on one is verified on its line and stops
        # each time the statement runs. The `do` of `do ... while (true)` runs
        # nothing, and a breakpoint there is reported as moved.
        source = """import Std.Io.Console as console;
import Std.Program as program;
let App = module:program.Entry (
    export override let main = func(args: string[]) -> program.ExitCode {
        let i = 0;
        while (i < 3) {
            i = i + 1;
            if (i == 2) {
                continue;
            }
            if (i == 3) {
                break;
            }
        }
        do {
            i = i + 1;
            if (i == 5) {
                break;
            }
        } while (true);
        console.print_line(i.to_string());
        return program.ExitCode.Ok;
    };
);
"""
        path = self.source('jumps.nra', source)
        self.launch(path)
        placed = self.client.request('setBreakpoints', {'source': {'path': str(path)},
                                     'breakpoints': [{'line': line} for line in (9, 12, 15, 18)]})['breakpoints']
        self.assertEqual([(b['verified'], b['line']) for b in placed], [(True, 9), (True, 12), (True, 16), (True, 18)])
        self.assertNotIn('message', placed[0])
        self.assertNotIn('message', placed[1])
        self.assertIn('moved to the next executable source location', placed[2]['message'])
        self.assertNotIn('message', placed[3])
        self.client.request('disconnect')
        self.client.close()
        self.client = Client()
        self.client.request('initialize', {'adapterID': 'neura', 'linesStartAt1': True, 'columnsStartAt1': True})
        self.assertEqual(self.stop_lines(path, [9, 12, 18]), [9, 12, 18])

    def test_stepping_enters_user_code_and_passes_value_members(self):
        path = self.source('members.nra', self.VALUE_MEMBERS)
        self.launch(path)
        self.client.request('setBreakpoints', {'source': {'path': str(path)}, 'breakpoints': [{'line': 16}, {'line': 20}]})
        self.client.request('configurationDone')
        self.assertEqual(self.client.event('stopped')['reason'], 'breakpoint')
        thread = self.client.request('threads')['threads'][0]['id']
        self.client.request('next', {'threadId': thread})
        self.assertEqual(self.client.event('stopped')['reason'], 'step')
        self.assertEqual(self.frame()['line'], 17)
        self.client.request('continue')
        self.assertEqual(self.client.event('stopped')['reason'], 'breakpoint')
        self.assertEqual(self.frame()['line'], 20)
        self.client.request('stepIn', {'threadId': thread})
        self.assertEqual(self.client.event('stopped')['reason'], 'step')
        self.assertIn('sum', self.frame()['name'])
        self.client.request('stepOut', {'threadId': thread})
        self.assertEqual(self.client.event('stopped')['reason'], 'step')
        frame = self.frame()
        self.assertIn('main', frame['name'])
        self.assertEqual(frame['line'], 20)
        self.client.request('next', {'threadId': thread})
        self.assertEqual(self.client.event('stopped')['reason'], 'step')
        self.assertEqual(self.frame()['line'], 21)
        self.client.request('setBreakpoints', {'source': {'path': str(path)}, 'breakpoints': []})
        self.client.request('continue')
        self.assertEqual(self.client.event('exited')['exitCode'], 0)

    def test_a_step_from_the_last_line_of_a_function_ends_in_its_caller(self):
        # `show` (line 9) has one line, which calls a generated to_string. A
        # step over or into it ends where `show` returns: main, on line 17.
        for step in ('next', 'stepIn'):
            with self.subTest(step=step):
                if step == 'stepIn':
                    self.client.close()
                    self.client = Client()
                    self.client.request('initialize', {'adapterID': 'neura', 'linesStartAt1': True, 'columnsStartAt1': True})
                path = self.source('members.nra', self.VALUE_MEMBERS)
                self.launch(path)
                self.client.request('setBreakpoints', {'source': {'path': str(path)}, 'breakpoints': [{'line': 9}]})
                self.client.request('configurationDone')
                self.assertEqual(self.client.event('stopped')['reason'], 'breakpoint')
                self.assertIn('show', self.frame()['name'])
                thread = self.client.request('threads')['threads'][0]['id']
                self.client.request(step, {'threadId': thread})
                self.assertEqual(self.client.event('stopped')['reason'], 'step')
                frame = self.frame()
                self.assertIn('main', frame['name'])
                self.assertEqual(frame['line'], 17)
                self.client.request('setBreakpoints', {'source': {'path': str(path)}, 'breakpoints': []})
                self.client.request('continue')
                self.assertEqual(self.client.event('exited')['exitCode'], 0)

    def test_a_trap_in_a_generated_member_names_the_callers_line(self):
        # A generated to_string has no source line of its own: the trap names
        # the nearest frame that has one, as the caller's, and its frames in
        # the stack trace have no source and line 0.
        source = """import Std.Program as program;
import Std.Io.Console as console;
const Tree = enum (Leaf(int), Node(Tree, Tree));
let App = module:program.Entry (
    export override let main = func(args: string[]) -> program.ExitCode {
        let tree = Tree.Leaf(0);
        for (let i in 0 .. 20000) {
            tree = Tree.Node(tree, Tree.Leaf(i));
        }
        console.print_line(tree.to_string());
        return program.ExitCode.Ok;
    };
);
"""
        path = self.source('deep.nra', source)
        self.launch(path)
        self.client.request('configurationDone')
        self.assertEqual(self.client.event('stopped', timeout=120)['reason'], 'exception')
        thread = self.client.request('threads')['threads'][0]['id']
        description = self.client.request('exceptionInfo', {'threadId': thread})['description']
        self.assertRegex(description, r'^frame depth limit exceeded: .* called from deep\.nra:10:\d+$')
        stack = self.client.request('stackTrace', {'threadId': thread})
        top = stack['stackFrames'][0]
        self.assertEqual(top['name'], 'aggregate to_string')
        self.assertNotIn('source', top)
        self.assertEqual((top['line'], top['column']), (0, 0))
        stack = self.client.request('stackTrace', {'threadId': thread, 'startFrame': stack['totalFrames'] - 2})
        main = next(frame for frame in stack['stackFrames'] if frame['name'] == 'App.main')
        self.assertEqual((main['source']['name'], main['line']), ('deep.nra', 10))
        self.client.request('continue')
        self.assertEqual(self.client.event('exited')['exitCode'], 139)

    def test_a_class_payloads_own_to_string_runs_through_a_generated_member(self):
        # The generated to_string of an enum calls its class payload's own
        # to_string (line 5). A breakpoint there stops once; a step out of it
        # ends on the line that called the generated member, not in it; a step
        # in from that line reaches the class's to_string.
        source = """import Std.Program as program;
import Std.Io.Console as console;
let Label = class (
    export let text: string = "";
    export override let to_string = func -> string => "<" + text + ">";
);
const Tag = enum (Plain(int), Named(Label));
let App = module:program.Entry (
    export override let main = func(args: string[]) -> program.ExitCode {
        let label: Label = new;
        label.text = "a";
        let tag = Tag.Named(label);
        console.print_line(tag.to_string());
        console.print_line("done");
        return program.ExitCode.Ok;
    };
);
"""
        path = self.source('label.nra', source)
        self.assertEqual(self.stop_lines(path, [5]), [5])
        for line, step, name, expected in ((5, 'stepOut', 'App.main', 13), (13, 'stepIn', 'Label.to_string', 5)):
            with self.subTest(step=step):
                self.client.close()
                self.client = Client()
                self.client.request('initialize', {'adapterID': 'neura', 'linesStartAt1': True, 'columnsStartAt1': True})
                self.launch(path)
                self.client.request('setBreakpoints', {'source': {'path': str(path)}, 'breakpoints': [{'line': line}]})
                self.client.request('configurationDone')
                self.assertEqual(self.client.event('stopped')['reason'], 'breakpoint')
                self.client.request('setBreakpoints', {'source': {'path': str(path)}, 'breakpoints': []})
                thread = self.client.request('threads')['threads'][0]['id']
                self.client.request(step, {'threadId': thread})
                self.assertEqual(self.client.event('stopped')['reason'], 'step')
                frame = self.frame()
                self.assertEqual((frame['name'], frame['line']), (name, expected))
                self.client.request('continue')
                self.assertEqual(self.client.event('exited')['exitCode'], 0)

    @staticmethod
    def lines_of(source, *texts):
        # The one-based line of each text, which occurs on exactly one line.
        rows = source.split('\n')
        found = []
        for text in texts:
            matches = [number for number, row in enumerate(rows, 1) if text in row]
            assert len(matches) == 1, (text, matches)
            found.append(matches[0])
        return found

    SELECTS = """import Std.Io.Console as console;
import Std.Program as program;
import Std.Time.Duration as durations;
import Std.Concurrent.Pending as pending;
import Std.Concurrent.Channel as channels;
import Std.Concurrent.Timer as timers;
import * from Std.Core.Result;
let App = module:program.Entry (
    export override let main = func(args: string[]) -> program.ExitCode {
        let got = 0;
        last sleeping = pending.start_sleep(durations.of_millis(1));
        select {
            let slept = sleeping.wait() => {
                got = got + 1;
            },
        }
        scope {
            let (out, incoming, closer) = channels.open<int>(1);
            let _ = out.send(7);
            select {
                let value = incoming.receive() => {
                    got = got + 10;
                },
            }
        }
        match (timers.after(durations.of_millis(1))) {
            Result.Ok(timer) => {
                select {
                    timer.wait() => {
                        got = got + 100;
                    },
                }
            },
            Result.Err(_) => {},
        }
        scope {
            let (quiet, silent, quiet_closer) = channels.open<int>(1);
            let (busy, ready, busy_closer) = channels.open<int>(1);
            let _ = busy.send(3);
            select {
                let first = silent.receive() => {
                    got = got + 1000;
                },
                let second = ready.receive() => {
                    got = got + 10000;
                },
            }
        }
        for (let i in 0 .. 2) {
            last short = pending.start_sleep(durations.of_millis(1));
            select {
                let _ = short.wait() => {
                    got = got + 100000;
                },
            }
        }
        console.print_line(got.to_string());
        return program.ExitCode.Ok;
    };
);
"""

    def test_a_select_stops_once_per_visit(self):
        # A select evaluates its arms' operands on their lines, waits on the
        # `select` line, binds the committed arm's result on the arm's line
        # and runs its body. Breakpoints on the select's line S, an arm's line
        # A and its body B stop S, A, B: the wait and the binding continue
        # the statement and are no new visits of S and A. So for a started
        # request, a channel receive and a timer wait; with two arms, each
        # arm's operand line once and then the committed arm's body; and once
        # per iteration in a loop.
        source = self.SELECTS
        request = self.lines_of(source, 'let slept', 'got = got + 1;')
        request = [request[0] - 1] + request
        channel = self.lines_of(source, 'let value = incoming', 'got = got + 10;')
        channel = [channel[0] - 1] + channel
        timer = self.lines_of(source, 'timer.wait()', 'got = got + 100;')
        timer = [timer[0] - 1] + timer
        two = self.lines_of(source, 'let first', 'got = got + 1000;', 'let second', 'got = got + 10000;')
        two = [two[0] - 1] + two
        loop = self.lines_of(source, 'let _ = short.wait()', 'got = got + 100000;')
        loop = [loop[0] - 1] + loop
        path = self.source('selects.nra', source)
        lines = request + channel + timer + two + loop
        self.assertEqual(self.stop_lines(path, lines),
                         request + channel + timer + [two[0], two[1], two[3], two[4]] + loop + loop)
        outputs = ''.join(e['body']['output'] for e in self.client.events if e.get('event') == 'output')
        self.assertIn('210111\n', outputs)

    def test_a_call_whose_arguments_stand_on_their_own_lines_stops_once_per_line(self):
        # The arguments run first, each on its line, then the call on the
        # call's line: each line once, and the return to the call's line is
        # no new visit.
        source = """import Std.Io.Console as console;
import Std.Program as program;
const first = func(n: int) -> int => n * 2;
const add = func(a: int, b: int) -> int => a + b;
let App = module:program.Entry (
    export override let main = func(args: string[]) -> program.ExitCode {
        let total = add(
            first(1),
            first(2)
        );
        console.print_line(
            total.to_string()
        );
        return program.ExitCode.Ok;
    };
);
"""
        path = self.source('call.nra', source)
        self.assertEqual(self.stop_lines(path, [7, 8, 9, 11, 12, 14]), [8, 9, 7, 12, 11, 14])
        outputs = ''.join(e['body']['output'] for e in self.client.events if e.get('event') == 'output')
        self.assertIn('6\n', outputs)

    def test_a_block_statement_stops_once_on_its_header(self):
        # The end of a block statement whose body allocates (a block, an if,
        # a match arm, a loop body, a select arm, `using`, a synchronized
        # method) and the end of a scope, which waits for its tasks, are no
        # new visits of the header's line: each header below stops once per
        # visit, the loop's once per iteration and once more when it ends.
        source = """import Std.Io.Console as console;
import Std.Io.Closeable as closeable;
import Std.Program as program;
import Std.Concurrent.Channel as channels;
import * from Std.Core.Result;
import * from Std.Core.Unit;
let Resource = class implements closeable.Closeable (
    export let close = func -> Result<Unit> => Result<Unit>.Ok(Unit.Value);
);
const Shape = enum (Dot, Line(int));
synchronized let Tally = class (
    let count: int = 0;
    export let bump = func -> int {
        let parts = [count, 1];
        count = parts[0] + parts[1];
        return count;
    };
);
const work = func(n: int) -> int => n + 1;
const used = func() -> Result<int> {
    using (const source = new Resource()) {
        let words = ["a", "b"];
        console.print_line(words[1]);
    }
    return Result<int>.Ok(1);
};
let App = module:program.Entry (
    export override let main = func(args: string[]) -> program.ExitCode {
        let total = 0;
        {
            let items = [1, 2, 3];
            total = total + items[0];
        }
        if (total > 0) {
            let more = [4, 5];
            total = total + more[1];
        }
        match (Shape.Line(3)) {
            Shape.Dot => {
                total = total + 1;
            },
            Shape.Line(n) => {
                let parts = [n, 2];
                total = total + parts[1];
            },
        }
        for (let i in 0 .. 2) {
            let extra = [i];
            total = total + extra[0];
        }
        scope {
            last task = spawn work(4);
            total = total + task.join();
        }
        scope {
            let (out, incoming, closer) = channels.open<int>(1);
            let _ = out.send(5);
            select {
                let value = incoming.receive() => {
                    let held = [1, 2];
                    total = total + held[0];
                },
            }
        }
        let tally: Tally = new;
        total = total + tally.bump();
        let outcome = used();
        console.print_line(total.to_string());
        return program.ExitCode.Ok;
    };
);
"""
        items, branch, match, arm, loop, task, send, receive, bump, using = self.lines_of(
            source, 'let items', 'if (total > 0)', 'match (Shape', 'Shape.Line(n) =>', 'for (let i', 'last task',
            'let _ = out.send', 'let value = incoming', 'export let bump', 'using (')
        block, tasks, channel, select = items - 1, task - 1, send - 2, send + 1
        path = self.source('blocks.nra', source)
        lines = [block, branch, match, arm, loop, tasks, channel, select, receive, bump, using]
        self.assertEqual(self.stop_lines(path, lines),
                         [block, branch, match, arm, loop, loop, loop, tasks, channel, select, receive, bump, using])
        outputs = ''.join(e['body']['output'] for e in self.client.events if e.get('event') == 'output')
        self.assertIn('b\n16\n', outputs)

    def test_a_spawn_line_stops_once_per_visit(self):
        # The generated constructors of the function value a `spawn` or a
        # lambda makes run on its line and are no new visits of it.
        source = """import Std.Io.Console as console;
import Std.Program as program;
const work = func(n: int) -> int => n + 1;
let App = module:program.Entry (
    export override let main = func(args: string[]) -> program.ExitCode {
        let total = 0;
        for (let i in 0 .. 2) {
            scope {
                last task = spawn work(4);
                let add = func(m: int) -> int => m + total;
                total = add(task.join());
            }
        }
        console.print_line(total.to_string());
        return program.ExitCode.Ok;
    };
);
"""
        spawn, lambda_, join = self.lines_of(source, 'spawn work', 'let add', 'add(task')
        path = self.source('spawned.nra', source)
        self.launch(path)
        self.client.request('setBreakpoints', {'source': {'path': str(path)},
                                               'breakpoints': [{'line': line} for line in (spawn, lambda_, join)]})
        self.client.request('configurationDone')
        stops = []
        while True:
            message = self.client.next()
            if message.get('event') == 'exited':
                self.assertEqual(message['body']['exitCode'], 0)
                break
            if message.get('event') == 'stopped':
                stack = self.client.request('stackTrace', {'threadId': message['body']['threadId']})['stackFrames']
                name = stack[0]['name']
                stops.append(('main' if name == 'App.main' else name.split('/')[-1], stack[0]['line']))
                self.assertLess(len(stops), 30, stops)
                self.client.request('continue')
        # The main frame visits each line once per iteration; the spawned
        # task's frame runs `work(4)` on the spawn line once, and the
        # lambda's frame runs its body on its line once.
        self.assertEqual([line for frame, line in stops if frame == 'main'], [spawn, lambda_, join] * 2)
        self.assertEqual(sorted(stops[3:5]), sorted([('main$1.$invoke', spawn), ('main$2.$invoke', lambda_)]), stops)
        self.assertEqual(len(stops), 10, stops)
        self.client.close()
        self.client = Client()
        self.client.request('initialize', {'adapterID': 'neura', 'linesStartAt1': True, 'columnsStartAt1': True})
        self.assertEqual(self.next_lines(path, spawn, 2), [lambda_, join])

    def test_every_task_dump_shows_a_parked_select_on_its_line(self):
        # The dump that --task-dump writes on a trap and the one SIGQUIT asks
        # for show a task parked in a select at the select's line, as the
        # report of a deadlock does, not at the line of the arm it binds.
        source = """import Std.Program as program;
import Std.Concurrent.Channel as channels;

const wait_for = func(incoming: channels.Receiver<int>) -> int {
    select {
        let value = incoming.receive() => {
            return 1;
        },
    }
    return 0;
};

let App = module:program.Entry (
    export override let main = func(args: string[]) -> program.ExitCode {
        scope {
            let (out, incoming, closer) = channels.open<int>(1);
            let waiter = spawn wait_for(incoming);
            let count: int32 = 0;
            while (true) {
                count = count + 1;
                if (args.length > 0 && count > 100000) {
                    count = 2147483647 + args.length;
                }
            }
        }
        return program.ExitCode.Ok;
    };
);
"""
        path = self.source('parked-dump.nra', source)
        image = self.root / 'parked-dump.nvr'
        subprocess.run([str(NEURA), 'build', str(path), '-o', str(image)], check=True, capture_output=True)
        parked = 'parked: select of receive on channel 1 (0 of 1 queued, 0 senders waiting)\n      wait_for at parked-dump.nra:5:5\n'
        # An argument makes the root overflow once the waiter has parked.
        trapped = subprocess.run([str(NEURA), 'run', '--task-dump', str(image), '--', 'x'], capture_output=True,
                                 text=True)
        self.assertEqual(trapped.returncode, 136, trapped.stderr)
        self.assertIn(parked, trapped.stderr)
        self.assertNotIn('parked-dump.nra:6:', trapped.stderr)
        if not hasattr(signal, 'SIGQUIT'):
            return
        # Without one it spins until the step limit; SIGQUIT asks for a
        # dump on the way, on the reference tier, whose speed the limit is
        # chosen for.
        spinning = subprocess.Popen([str(NEURA), 'run', '--tier=0', '--max-steps', '30000000', str(image)],
                                    stdout=subprocess.DEVNULL, stderr=subprocess.PIPE, text=True)
        time.sleep(1)
        spinning.send_signal(signal.SIGQUIT)
        _, stderr = spinning.communicate(timeout=120)
        self.assertEqual(spinning.returncode, 152, stderr)
        self.assertEqual(stderr.count('task 0  root  running\n'), 1, stderr)
        self.assertIn(parked, stderr)
        self.assertNotIn('parked-dump.nra:6:', stderr)

    def test_a_parked_select_and_its_trap_name_the_select(self):
        # A task parked in a select is shown on the select's line, and the
        # trap that ends a run with every task parked names that position.
        source = """import Std.Program as program;
import Std.Concurrent.Channel as channels;
let App = module:program.Entry (
    export override let main = func(args: string[]) -> program.ExitCode {
        let got = 0;
        scope {
            let (out, incoming, closer) = channels.open<int>(1);
            select {
                let value = incoming.receive() => {
                    got = 1;
                },
            }
            let _ = out.send(got);
        }
        return program.ExitCode.Ok;
    };
);
"""
        path = self.source('parked.nra', source)
        self.launch(path)
        self.client.request('configurationDone')
        stopped = self.client.event('stopped')
        self.assertEqual(stopped['reason'], 'exception')
        description = self.client.request('exceptionInfo', {'threadId': stopped['threadId']})['description']
        self.assertTrue(description.startswith('deadlock: all tasks are parked'), description)
        self.assertIn('parked: select of receive', description)
        self.assertIn('App.main at parked.nra:8:13\n', description)
        frame = self.frame()
        self.assertEqual((frame['name'], frame['source']['name'], frame['line'], frame['column']),
                         ('App.main', 'parked.nra', 8, 13))
        self.client.request('continue')
        self.assertEqual(self.client.event('exited')['exitCode'], 134)
        # `neura run` of an ordinary image names the select's line too: the
        # block the task waits in, not the arm's binding it resumes at.
        image = self.root / 'parked.nvr'
        subprocess.run([str(NEURA), 'build', str(path), '-o', str(image)], check=True, capture_output=True)
        for _ in range(2):
            result = subprocess.run([str(NEURA), 'run', str(image)], capture_output=True, text=True)
            self.assertEqual(result.returncode, 134)
            self.assertIn('parked: select of receive', result.stderr)
            self.assertIn('    App.main at parked.nra:8:13\n', result.stderr)
            self.assertNotIn('parked.nra:9:', result.stderr)
        # Without a source map the frame names the select's block, the one
        # the source map places on the select's line.
        bare = self.root / 'parked-bare.nvr'
        subprocess.run([str(NEURA), 'build', '--no-source-map', str(path), '-o', str(bare)], check=True,
                       capture_output=True)
        result = subprocess.run([str(NEURA), 'run', str(bare)], capture_output=True, text=True)
        self.assertEqual(result.returncode, 134)
        found = re.search(r'\n    (?:App\.main at )?function (\d+) block (\d+)\n', result.stderr)
        self.assertTrue(found, result.stderr)
        shown = subprocess.run([str(NEURA), 'inspect-image', '--json', str(image)], check=True,
                               capture_output=True, text=True)
        functions = json.loads(shown.stdout)['functions']
        function = next(item for item in functions if item['id'] == int(found.group(1)))
        block = next(item for item in function['blocks'] if item['id'] == int(found.group(2)))
        self.assertEqual((block['source']['line'], block['source']['column']), (8, 13))

    DO_WHILE = """import Std.Io.Console as console;
import Std.Program as program;
let App = module:program.Entry (
    let counts = iterator(limit: int) -> int {
        let n = 0;
        do {
            n = n + 1;
            yield n;
        } while (n < limit);
    };
    export override let main = func(args: string[]) -> program.ExitCode {
        let i = 0;
        do {
            i = i + 1;
            if (i == 2) {
                continue;
            }
            console.print_line(i.to_string());
        } while ([i, 0][0] < 3);
        do { i = i + 1; } while (i < 5);
        let total = 0;
        for (let v in counts(2)) {
            total = total + v;
        }
        console.print_line($"{i} {total}");
        return program.ExitCode.Ok;
    };
);
"""

    def test_a_do_while_stops_on_do_once_and_on_while_per_test(self):
        # The debugger's build runs a do-while body first and tests the
        # condition on its own line: the `do` line stops once per run of the
        # statement, the `while` line once per test, also after `continue`
        # and in a generator; a loop on one line stops once per iteration.
        # Stepping reaches the `continue` on its own line.
        path = self.source('dowhile.nra', self.DO_WHILE)
        self.assertEqual(self.stop_lines(path, [6, 7, 9, 13, 14, 18, 19, 20]),
                         [13, 14, 18, 19, 14, 19, 14, 18, 19, 20, 20, 6, 7, 9, 7, 9])
        outputs = ''.join(e['body']['output'] for e in self.client.events if e.get('event') == 'output')
        self.assertIn('1\n3\n5 3\n', outputs)
        self.client.close()
        self.client = Client()
        self.client.request('initialize', {'adapterID': 'neura', 'linesStartAt1': True, 'columnsStartAt1': True})
        self.assertEqual(self.next_lines(path, 13, 9), [14, 15, 18, 19, 14, 15, 16, 19, 14])

    SCOPE_LOOP = """import Std.Io.Console as console;
import Std.Program as program;
const work = func(n: int) -> int => n + 1;
let App = module:program.Entry (
    export override let main = func(args: string[]) -> program.ExitCode {
        let total = 0;
        while (true) {
            scope {
                last task = spawn work(total);
                total = task.join();
                if (total == 3) {
                    break;
                }
            }
        }
        let n = 0;
        while (n < 3) { scope {
            last other = spawn work(n);
            n = other.join();
        } }
        console.print_line(total.to_string());
        return program.ExitCode.Ok;
    };
);
"""

    EVENT_LOOP = """import Std.Io.Console as console;
import Std.Program as program;
import Std.Concurrent.Channel as channels;
let App = module:program.Entry (
    export override let main = func(args: string[]) -> program.ExitCode {
        let total = 0;
        let (out, incoming, closer) = channels.open<int>(32);
        for (let k in 0 .. 6) {
            let _ = out.send(1);
        }
        while (true) {
            select {
                let v = incoming.receive() => { total = total + 1; if (total == 3) { break; } },
            }
        }
        while (total < 6) {
            let _ = out.send(1);
            select {
                let v = incoming.receive() => {
                    total = total + 1;
                },
            }
        }
        for (let i in 0 .. 3) { select { let v = incoming.receive() => { total = total + 1; }, } }
        console.print_line(total.to_string());
        return program.ExitCode.Ok;
    };
);
"""

    def next_lines(self, path, start, count):
        # Stops on `start`, then the lines of `count` steps over.
        self.launch(path)
        self.client.request('setBreakpoints', {'source': {'path': str(path)}, 'breakpoints': [{'line': start}]})
        self.client.request('configurationDone')
        stopped = self.client.event('stopped')
        self.assertEqual(stopped['reason'], 'breakpoint')
        self.client.request('setBreakpoints', {'source': {'path': str(path)}, 'breakpoints': []})
        lines = []
        for _ in range(count):
            self.client.request('next', {'threadId': stopped['threadId']})
            stopped = self.client.event('stopped')
            self.assertEqual(stopped['reason'], 'step')
            lines.append(self.frame()['line'])
        self.client.request('continue')
        self.assertEqual(self.client.event('exited')['exitCode'], 0)
        return lines

    def test_a_loop_around_a_scope_or_select_stops_each_iteration(self):
        # The statement a scope's or a select's wait continues ends when the
        # statement runs again: a loop around it stops on its lines once per
        # iteration, also when no other line runs between two iterations
        # (`while (true)`, or the loop's and the statement's headers on one
        # line), for breakpoints and for steps over.
        scopes = self.source('scopes.nra', self.SCOPE_LOOP)
        self.assertEqual(self.stop_lines(scopes, [8, 10, 11, 17, 19]),
                         [8, 10, 11] * 3 + [17, 19] * 3 + [17])
        self.client.close()
        self.client = Client()
        self.client.request('initialize', {'adapterID': 'neura', 'linesStartAt1': True, 'columnsStartAt1': True})
        self.assertEqual(self.next_lines(scopes, 10, 11), [11, 8, 9, 10, 11, 8, 9, 10, 11, 12, 16])
        self.client.close()
        self.client = Client()
        self.client.request('initialize', {'adapterID': 'neura', 'linesStartAt1': True, 'columnsStartAt1': True})
        events = self.source('events.nra', self.EVENT_LOOP)
        self.assertEqual(self.stop_lines(events, [12, 13, 16, 17, 18, 19, 20, 24]),
                         [12, 13] * 3 + [16, 17, 18, 19, 20] * 3 + [16] + [24] * 4)
        outputs = ''.join(e['body']['output'] for e in self.client.events if e.get('event') == 'output')
        self.assertIn('9\n', outputs)
        self.client.close()
        self.client = Client()
        self.client.request('initialize', {'adapterID': 'neura', 'linesStartAt1': True, 'columnsStartAt1': True})
        self.assertEqual(self.next_lines(events, 12, 6), [13, 12, 13, 12, 13, 16])

    SPIN = """import Std.Io.Console as console;
import Std.Program as program;
let App = module:program.Entry (
    export override let main = func(args: string[]) -> program.ExitCode {
        let i = 0;
        while (true) {
            let parts = [i, 1];
            i = i + parts[1];
            if (i == -1) {
                console.print_line("never");
            }
        }
        return program.ExitCode.Ok;
    };
);
"""

    def test_a_frame_in_a_block_without_a_position_shows_its_last_line(self):
        # In the debugger's build the release of the loop body's storage and
        # the join after the `if` have no position. A step-limit trap, at
        # each of the steps of one iteration, and a pause after each step,
        # show main at the last line it ran there: never line 0, never its
        # caller's line.
        path = self.source('spin.nra', self.SPIN)
        loop = range(6, 12)
        for steps in range(12, 26):
            with self.subTest(steps=steps):
                self.client.close()
                self.client = Client()
                self.client.request('initialize', {'adapterID': 'neura', 'linesStartAt1': True, 'columnsStartAt1': True})
                self.launch(path, maxSteps=steps)
                self.client.request('configurationDone')
                stopped = self.client.event('stopped')
                self.assertEqual(stopped['reason'], 'exception')
                description = self.client.request('exceptionInfo', {'threadId': stopped['threadId']})['description']
                self.assertRegex(description, r'^step limit exceeded: .* at spin\.nra:(\d+):\d+$')
                self.assertIn(int(description.rsplit(':', 2)[1]), loop)
                frame = self.frame()
                self.assertEqual((frame['name'], frame['source']['name']), ('App.main', 'spin.nra'))
                self.assertIn(frame['line'], loop)
                self.client.request('continue')
                self.assertEqual(self.client.event('exited')['exitCode'], 152)
        # A pause asked for while the program is stopped stops at the next
        # block it runs, whatever its position: twenty in a row cover more
        # than an iteration.
        self.client.close()
        self.client = Client()
        self.client.request('initialize', {'adapterID': 'neura', 'linesStartAt1': True, 'columnsStartAt1': True})
        self.launch(path)
        self.client.request('setBreakpoints', {'source': {'path': str(path)}, 'breakpoints': [{'line': 8}]})
        self.client.request('configurationDone')
        stopped = self.client.event('stopped')
        self.client.request('setBreakpoints', {'source': {'path': str(path)}, 'breakpoints': []})
        lines = []
        for _ in range(20):
            self.client.request('pause', {'threadId': stopped['threadId']})
            self.client.request('continue')
            stopped = self.client.event('stopped')
            self.assertEqual(stopped['reason'], 'pause')
            frame = self.frame()
            self.assertEqual((frame['name'], frame['source']['name']), ('App.main', 'spin.nra'))
            lines.append(frame['line'])
        self.assertTrue(set(lines) <= set(loop), lines)
        self.assertGreater(len(set(lines)), 2, lines)

    def test_an_ordinary_image_keeps_the_positions_of_block_ends(self):
        # Only the debugger's build drops the positions of a block's end: a
        # step-limit trap of `neura run` in the loop's storage release, at
        # the end of a body that ends in an `if`, names the loop's own line.
        path = self.source('spin.nra', self.SPIN)
        image = self.root / 'spin.nvr'
        subprocess.run([str(NEURA), 'build', str(path), '-o', str(image)], check=True, capture_output=True)
        seen = set()
        for steps in range(1000, 1030):
            result = subprocess.run([str(NEURA), 'run', '--max-steps', str(steps), str(image)],
                                    capture_output=True, text=True)
            self.assertEqual(result.returncode, 152)
            self.assertNotIn('called from', result.stderr)
            seen.update(line for line in range(6, 12) if f' at spin.nra:{line}:' in result.stderr)
        self.assertIn(6, seen)
        # The position of every block of `main` in an ordinary image, in the
        # image's block order, with a block, an `if`, a loop, a `select` and
        # a `scope`: the ends of these statements keep the positions the
        # converter gives them, and the debugger's stops add none.
        path = self.source('positions.nra', """import Std.Concurrent.Channel as channels;
import Std.Io.Console as console;
import Std.Program as program;
let App = module:program.Entry (
    export override let main = func(args: string[]) -> program.ExitCode {
        let total = 0;
        {
            let inner = 2;
            total = total + inner;
        }
        if (total > 1) {
            total = total * 3;
        }
        for (let i = 0; i < 3; i++) {
            total = total + i;
        }
        let (out, inbox, closer) = channels.open<int>(1);
        out.send(4);
        select {
            let value = inbox.receive() => {
                total = total + 10;
            },
        }
        scope {
            last task = spawn console.print_line(total.to_string());
        }
        return program.ExitCode.Ok;
    };
);
""")
        image = self.root / 'positions.nvr'
        subprocess.run([str(NEURA), 'build', str(path), '-o', str(image)], check=True, capture_output=True)
        summary = json.loads(subprocess.run([str(NEURA), 'inspect-image', '--json', str(image)], check=True,
                                            capture_output=True, text=True).stdout)
        functions = [[(block['source']['line'], block['source']['column']) for block in function['blocks']
                      if block.get('source', {}).get('path') == 'positions.nra'] for function in summary['functions']]
        main = [blocks for blocks in functions if blocks and blocks[0] == (6, 9)]
        self.assertEqual(main, [[(6, 9), (12, 21), (14, 9), (14, 9), (15, 21), (17, 36), (14, 32), (18, 9), (18, 9),
                                 (20, 25), (20, 25), (19, 9), (20, 25), (20, 25), (21, 25), (25, 50), (25, 25),
                                 (25, 25), (25, 25), (25, 25), (25, 25), (24, 9), (27, 9)]])

    def test_trap_inspection_and_no_reverse_debug_claim(self):
        path = self.source('trap.nra', '''import Std.Program as program;
let App = module:program.Entry (
    export override let main = func(args: string[]) -> program.ExitCode {
        let value: int32 = 0;
        value = 1 / value;
        return program.ExitCode.Ok;
    };
);
''')
        self.launch(path)
        self.client.request('configurationDone')
        self.assertEqual(self.client.event('stopped')['reason'], 'exception')
        info = self.client.request('exceptionInfo', {'threadId': 1})
        self.assertIn('trap', info['exceptionId'])
        self.assertEqual(info['breakMode'], 'unhandled')
        self.assertTrue(self.frame())
        self.client.request('continue')
        self.assertEqual(self.client.event('exited')['exitCode'], 136)
        self.client.event('terminated')

    def test_spawned_task_has_real_threads_frames_and_values(self):
        source = """import Std.Program as program;
import Std.Io.Console as console;
const do_work = func(input: int32) -> int32 {
    let result = input + 1;
    return result;
};
let App = module:program.Entry (
    export override let main = func(args: string[]) -> program.ExitCode {
        scope {
            last task = spawn do_work(4);
            last outcome = task.join();
            console.print_line(outcome.to_string());
        }
        return program.ExitCode.Ok;
    };
);
"""
        path = self.source('tasks.nra', source)
        self.launch(path)
        self.client.request('setBreakpoints', {'source': {'path': str(path)}, 'breakpoints': [{'line': 5}]})
        self.client.request('configurationDone')
        stopped = self.client.event('stopped')
        threads = self.client.request('threads')['threads']
        self.assertGreaterEqual(len(threads), 2)
        stack = self.client.request('stackTrace', {'threadId': stopped['threadId']})['stackFrames']
        self.assertIn('do_work', stack[0]['name'])
        self.assertEqual(self.client.request('evaluate', {'frameId': stack[0]['id'], 'expression': 'input'})['result'], '4')
        self.assertEqual(self.client.request('evaluate', {'frameId': stack[0]['id'], 'expression': 'result'})['result'], '5')
        self.client.request('continue')
        self.assertEqual(self.client.event('exited')['exitCode'], 0)
        self.client.event('terminated')

    def test_started_request_runs_and_stops_between_start_and_wait(self):
        # A started host request (Std.Concurrent.Pending, docs/lang/Concurrency.md
        # section 6) under the debugger: a breakpoint between the start and
        # the wait stops in the task with the request pending, and the
        # program then selects on it, waits for it and exits normally. A 0 ms
        # sleep has completed before the task parks, so its answer is
        # delivered by the same poll that reports every task parked: the
        # adapter must run the woken task then, not wait for another event.
        for millis in (0, 1):
            with self.subTest(millis=millis):
                if millis:
                    self.client.close()
                    self.client = Client()
                    self.client.request('initialize', {'adapterID': 'neura', 'linesStartAt1': True,
                                                       'columnsStartAt1': True})
                self.started_request_session(millis)

    def started_request_session(self, millis):
        source = """import Std.Program as program;
import Std.Io.Console as console;
import Std.Time.Duration as durations;
import Std.Concurrent.Pending as pending;
import Std.Core.Result as result;
import * from Std.Core.Unit;
const sleep_once = func(millis: int64) -> string {
    last sleeping = pending.start_sleep(durations.of_millis(millis));
    let marker = millis + 1;
    select {
        let outcome = sleeping.wait() => {
            marker = marker + 1;
        },
    }
    return match (sleeping.wait()) {
        result.Result.Ok(_) => "slept " + marker.to_string(),
        result.Result.Err(_) => "failed",
    };
};
let App = module:program.Entry (
    export override let main = func(args: string[]) -> program.ExitCode {
        scope {
            last task = spawn sleep_once(MILLIS);
            console.print_line(task.join());
        }
        return program.ExitCode.Ok;
    };
);
""".replace('MILLIS', str(millis))
        path = self.source(f'started-{millis}.nra', source)
        self.launch(path)
        self.client.request('setBreakpoints', {'source': {'path': str(path)}, 'breakpoints': [{'line': 9}]})
        self.client.request('configurationDone')
        stopped = self.client.event('stopped')
        stack = self.client.request('stackTrace', {'threadId': stopped['threadId']})['stackFrames']
        self.assertIn('sleep_once', stack[0]['name'])
        self.assertEqual(stack[0]['line'], 9)
        self.assertEqual(self.client.request('evaluate', {'frameId': stack[0]['id'], 'expression': 'millis'})['result'],
                         str(millis))
        self.client.request('continue')
        try:
            exited = self.client.event('exited', timeout=30)
        except queue.Empty:
            received = [(e.get('event'), e.get('body')) for e in self.client.events]
            self.fail(f'no exited event after continue; events received: {received}')
        self.assertEqual(exited['exitCode'], 0)
        self.client.event('terminated')
        outputs = ''.join(e['body']['output'] for e in self.client.events if e.get('event') == 'output')
        self.assertIn(f'slept {millis + 2}', outputs)

    def test_stdin_is_separate_from_protocol_and_wait_is_cancellable(self):
        path = self.source('input.nra', """import Std.Program as program;
import Std.Io.Console as console;
let App = module:program.Entry (
    export override let main = func(args: string[]) -> program.ExitCode {
        last line = console.read_line();
        console.print_line("input received");
        return program.ExitCode.Ok;
    };
);
""")
        self.launch(path)
        self.client.request('configurationDone')
        time.sleep(.03)
        self.client.request('pause', {'threadId': 1})
        self.assertEqual(self.client.event('stopped')['reason'], 'pause')
        self.client.request('neura/input', {'text': 'hello from the debugger\n'})
        self.client.request('continue')
        self.assertEqual(self.client.event('exited')['exitCode'], 0)
        self.client.event('terminated')
        output = ''.join(e['body']['output'] for e in self.client.events if e.get('event') == 'output')
        self.assertIn('input received', output)

    def test_launch_environment_sets_removes_and_validates(self):
        # The launch's "env" sets variables and removes, with null, one the
        # adapter inherited, before the program runs.
        self.client.close()
        os.environ['NEURA_DAP_REMOVED'] = 'inherited'
        try:
            self.client = Client()
        finally:
            del os.environ['NEURA_DAP_REMOVED']
        self.client.request('initialize', {'adapterID': 'neura', 'linesStartAt1': True, 'columnsStartAt1': True})
        path = self.source('environment.nra', """import Std.Io.Console as console;
import Std.Program as program;
let App = module:program.Entry (
    export override let main = func(args: string[]) -> program.ExitCode {
        for (let name in args) {
            match (program.Environment.get(name)) {
                program.Environment.Lookup.Found(value) => {
                    console.print_line(name + "=" + value);
                },
                program.Environment.Lookup.Missing => {
                    console.print_line(name + " unset");
                },
                program.Environment.Lookup.Failed(_) => {
                    console.print_line(name + " denied");
                },
            }
        }
        return program.ExitCode.Ok;
    };
);
""")
        self.launch(path, args=['NEURA_DAP_VALUE', 'NEURA_DAP_REMOVED'],
                    env={'NEURA_DAP_VALUE': 'from launch \u00e9', 'NEURA_DAP_REMOVED': None})
        self.client.request('configurationDone')
        self.assertEqual(self.client.event('exited')['exitCode'], 0)
        self.client.event('terminated')
        output = ''.join(e['body']['output'] for e in self.client.events if e.get('event') == 'output')
        self.assertIn('NEURA_DAP_VALUE=from launch \u00e9', output)
        self.assertIn('NEURA_DAP_REMOVED unset', output)
        for env, message in (({'NEURA_DAP_VALUE': 5}, 'environment values must be strings or null'),
                             ({'NEURA_DAP=VALUE': 'x'}, 'invalid environment variable name')):
            with self.subTest(env=env):
                self.client.close()
                self.client = Client()
                self.client.request('initialize', {'adapterID': 'neura'})
                failed = self.client.request('launch', {'program': str(path), 'cwd': str(self.root), 'env': env},
                                             success=False)
                self.assertIn(message, failed['message'])

    def test_a_retired_tuple_literal_is_not_launched(self):
        # A tuple literal in square brackets is E0288, which lowering finds
        # only through a diagnostic sink; the launch fails with it rather
        # than run the literal as a tuple.
        path = self.source('bracket-tuple.nra', """import Std.Program as program;
let pair: (int32, string) = [1, "a"];
let App = module:program.Entry (
    export override let main = func(args: string[]) -> program.ExitCode {
        return program.ExitCode.Ok;
    };
);
""")
        failed = self.client.request('launch', {'program': str(path), 'cwd': str(self.root)}, success=False)
        self.assertIn('a tuple literal in square brackets is retired', failed['message'])

    def test_expressions_of_the_revised_forms(self):
        # The evaluator reads the forms of docs/lang/Neura0.3.1.md as the
        # compiler does: a value `if`, a tuple in parentheses and `+` on
        # strings are values; `&`, the conditional operator and `..` on
        # strings are refused, and arithmetic stays outside the subset.
        source = '''import Std.Program as program;
let App = module:program.Entry (
    export override let main = func(args: string[]) -> program.ExitCode {
        let counter: int32 = 2;
        let name: string = "Ada";
        let ready: bool = true;
        return program.ExitCode.Ok;
    };
);
'''
        path = self.source('forms.nra', source)
        self.launch(path)
        self.client.request('setBreakpoints', {'source': {'path': str(path)}, 'breakpoints': [{'line': 7}]})
        self.client.request('configurationDone')
        self.assertEqual(self.client.event('stopped')['reason'], 'breakpoint')
        frame = self.frame()

        def evaluate(expression):
            return self.client.request('evaluate', {'frameId': frame['id'], 'expression': expression})

        def refused(expression):
            return self.client.request('evaluate', {'frameId': frame['id'], 'expression': expression},
                                       success=False)['message']

        self.assertEqual(evaluate('if (ready) counter else 0')['result'], '2')
        self.assertEqual(evaluate('if (!ready) 1 else if (counter == 2) 7 else 9')['result'], '7')
        self.assertEqual(evaluate('if (counter > 1) true else false && missing')['result'], 'true')
        # The arm not taken is read, never evaluated.
        self.assertEqual(evaluate('if (ready) 1 else missing.field[9]')['result'], '1')
        self.assertIn("needs 'else'", refused('if (ready) 1'))
        # The image holds no tuple type here, so the value's type is not named.
        self.assertEqual(evaluate('(counter, name)')['result'], '(2, "Ada")')
        self.assertEqual(evaluate('(counter,)')['result'], '(2,)')
        self.assertEqual(evaluate('(counter, ready)[1]')['result'], 'true')
        self.assertEqual(evaluate('(counter) == 2')['result'], 'true')
        self.assertIn('out of bounds', refused('(counter, ready)[2]'))
        self.assertIn("'()' is not a value", refused('()'))
        joined = evaluate('"Hello, " + name + "!\\n"')
        self.assertEqual((joined['result'], joined['type']), ('"Hello, Ada!\\n"', 'string'))
        self.assertEqual(evaluate('name + ""')['result'], '"Ada"')
        self.assertIn("'+' joins a string only with a string", refused('name + counter'))
        self.assertIn('arithmetic is not evaluated', refused('counter + 1'))
        self.assertIn("'..' is retired", refused('"Hello, " .. name'))
        self.assertIn("'&' marks a place bound as a reference", refused('&counter'))
        self.assertIn("'&' marks a place bound as a reference", refused('ready && &ready'))
        self.assertEqual(evaluate('ready && ready')['result'], 'true')
        self.assertIn("'c ? a : b' is retired", refused('ready ? 1 : 2'))

    def test_expressions_of_nested_tuples_shown_strings_and_getters(self):
        # A tuple inside a tuple is indexed in turn; a string is joined unless
        # the runtime showed it shortened, whatever it ends with; an
        # interpolated string and a field read through a getter are refused.
        source = '''import Std.Program as program;
let Box = class (
    export let size: int32 = 4;
    export let doubled: int32 = 0;
        | get: {
            return size * 2;
        };
);
const effect = func() -> int => 1;
let App = module:program.Entry (
    export override let main = func(args: string[]) -> program.ExitCode {
        let name: string = "Ada";
        let box = new Box();
        let tricky = "ends with …";
        let long = "''' + 'x' * 600 + '''";
        let ready = true;
        let pair = (1, ("a", 2));
        return program.ExitCode.Ok;
    };
);
'''
        path = self.source('shown.nra', source)
        self.launch(path)
        self.client.request('setBreakpoints', {'source': {'path': str(path)}, 'breakpoints': [{'line': 18}]})
        self.client.request('configurationDone')
        self.assertEqual(self.client.event('stopped')['reason'], 'breakpoint')
        frame = self.frame()

        def evaluate(expression):
            return self.client.request('evaluate', {'frameId': frame['id'], 'expression': expression})

        def refused(expression):
            return self.client.request('evaluate', {'frameId': frame['id'], 'expression': expression},
                                       success=False)['message']

        self.assertEqual(evaluate('((1, 2), 3)[0][1]')['result'], '2')
        self.assertEqual(evaluate('((1, (name, 5)), 3)[0][1][0]')['result'], '"Ada"')
        self.assertEqual(evaluate('((1, 2), 3)[0]')['result'], '(1, 2)')
        self.assertIn('out of bounds', refused('((1, 2), 3)[0][2]'))
        self.assertEqual(evaluate('tricky + "y"')['result'], '"ends with …y"')
        self.assertIn('shown shortened', refused('long + "y"'))
        self.assertIn('shown shortened', refused('"' + 'x' * 600 + '" + "y"'))
        self.assertIn('interpolated string', refused('$"{name}"'))
        self.assertEqual(evaluate('box.size')['result'], '4')
        self.assertIn('getter', refused('box.doubled'))
        # What an 'if' value cannot take is named, here the call.
        self.assertIn("'(' after a value in an 'if' value", refused('if (!ready) effect() else 1'))
        self.assertIn("unexpected 'then'", refused('if (ready) 1 then 2'))
        # An index is an integer.
        for expression in ('(1, 2)[ready]', '(1, 2)["0"]', '(1, 2)[(0,)]'):
            self.assertIn('an index must be an integer', refused(expression))
        self.assertIn('debug index 2 is out of bounds', refused('(1, 2)[2]'))
        # A tuple local reads by its name and by index.
        self.assertEqual(evaluate('pair')['result'], '(1, ("a", 2))')
        self.assertEqual(evaluate('pair[1][0]')['result'], '"a"')
        self.assertEqual(evaluate('pair[1][1]')['result'], '2')

    def test_a_prebuilt_image_records_the_fields_read_through_a_getter(self):
        # The program never reads `doubled` or `label`, so the image has no
        # getter for either; its GETR section still lists them, also under
        # the subclass that inherits `doubled`, and a watch is refused. An
        # image without the section, or with one of another version, shows
        # the stored value as before; a malformed one is refused whole.
        source = '''import Std.Program as program;
import Std.Io.Console as console;
let Box = class (
    export let size: int32 = 4;
    export let doubled: int32 = 0;
        | get: {
            return size * 2;
        };
);
let Crate = class: Box (
    export let label: string = "stored";
        | get: "read " + label;
);
let App = module:program.Entry (
    export override let main = func(args: string[]) -> program.ExitCode {
        let box = new Box();
        let crate = new Crate();
        console.print_line("ready");
        console.print_line("stop");
        return program.ExitCode.Ok;
    };
);
'''
        path = self.source('getters.nra', source)
        image = self.root / 'getters.nvr'
        subprocess.run([NEURA, 'build', '--no-optimize', path, '-o', image], check=True, cwd=self.root)
        assembly = subprocess.check_output([NEURA, 'disassemble', image], text=True, cwd=self.root)
        prefix = 'section "GETR" '
        record = next(line for line in assembly.splitlines() if line.startswith(prefix))
        names = next(line for line in assembly.splitlines() if line.startswith('section "NAME" '))
        self.assertNotIn(b'$get_', bytes.fromhex(names.removeprefix('section "NAME" ')))
        getters = bytes.fromhex(record.removeprefix(prefix))
        # Version 1, three fields: Box.doubled, Crate.doubled, Crate.label.
        self.assertEqual(getters[:8], (1).to_bytes(4, 'little') + (3).to_bytes(4, 'little'))

        def assembled(name, text):
            built = self.root / (name + '.nvr')
            subprocess.run([NEURA, 'assemble', self.source(name + '.nvra', text), '-o', built], check=True,
                           cwd=self.root)
            return built

        stripped = assembled('without-getters', assembly.replace(record + '\n', ''))
        later = assembled('later-getters', assembly.replace(record, prefix + ((2).to_bytes(4, 'little') +
                                                                              getters[4:]).hex()))
        subprocess.run([NEURA, 'build', '--no-source-map', path, '-o', self.root / 'bare.nvr'], check=True,
                       cwd=self.root)
        self.assertNotIn(b'GETR', (self.root / 'bare.nvr').read_bytes())
        for program, refused in [(image, True), (stripped, False), (later, False)]:
            with self.subTest(image=program.name):
                client = Client()
                try:
                    client.request('initialize', {'adapterID': 'neura', 'linesStartAt1': True, 'columnsStartAt1': True})
                    client.request('launch', {'program': str(program), 'cwd': str(self.root)})
                    client.event('initialized')
                    client.request('setBreakpoints', {'source': {'path': str(path)}, 'breakpoints': [{'line': 19}]})
                    client.request('configurationDone')
                    self.assertEqual(client.event('stopped')['reason'], 'breakpoint')
                    thread = client.request('threads')['threads'][0]
                    frame = client.request('stackTrace', {'threadId': thread['id']})['stackFrames'][0]
                    for expression, stored in [('box.doubled', '0'), ('crate.doubled', '0'),
                                               ('crate.label', '"stored"'), ('box.size', '4')]:
                        answer = client.request('evaluate', {'frameId': frame['id'], 'expression': expression},
                                                success=not refused or expression == 'box.size')
                        if refused and expression != 'box.size':
                            self.assertIn('read through its getter', answer['message'])
                        else:
                            self.assertEqual(answer['result'], stored, expression)
                finally:
                    client.close()

        # A record that names no field, or a count the bytes do not hold,
        # makes the image malformed for every reader.
        original = image.read_bytes()
        self.assertEqual(original.count(getters), 1)
        for name, crafted in [('outside', getters[:8] + (0xFFFF).to_bytes(4, 'little') + getters[12:]),
                              ('count', getters[:4] + (4).to_bytes(4, 'little') + getters[8:]),
                              ('order', getters[:8] + getters[16:24] + getters[8:16] + getters[24:])]:
            with self.subTest(malformed=name):
                bad = self.root / f'bad-{name}.nvr'
                bad.write_bytes(original.replace(getters, crafted))
                inspected = subprocess.run([NEURA, 'inspect-image', '--json', bad], capture_output=True, text=True,
                                           cwd=self.root)
                self.assertNotEqual(inspected.returncode, 0)
                self.assertIn('GETR', inspected.stderr)
                ran = subprocess.run([NEURA, 'run', bad], capture_output=True, text=True, cwd=self.root)
                self.assertNotEqual(ran.returncode, 0)
                self.assertIn('GETR', ran.stderr)
                client = Client()
                try:
                    client.request('initialize', {'adapterID': 'neura', 'linesStartAt1': True, 'columnsStartAt1': True})
                    failed = client.request('launch', {'program': str(bad), 'cwd': str(self.root)}, success=False)
                    self.assertIn('GETR', failed['message'])
                finally:
                    client.close()

    def test_a_request_that_is_not_json_is_answered_and_the_adapter_keeps_serving(self):
        # `\udcff` escapes half of a UTF-16 pair, which no text holds: each
        # such request, of whatever command, is answered as failed, under its
        # own `seq` where the rest of the body can be read, and the next
        # request is served.
        bodies = [(b'{"seq": 50, "type": "request", "command": "source", "arguments": {"source": {"path": "\\udcff"}}}',
                   50, 'source'),
                  (b'{"seq": 51, "type": "request", "command": "evaluate", "arguments": {"expression": "name\\udcff"}}',
                   51, 'evaluate'),
                  (b'{"seq": 52, "type": "request", "command": "threads\\udcff"}', 52, 'threads\ufffd'),
                  (b'{"seq": 53, "type": "request", ', 0, '')]
        for body, sequence, command in bodies:
            with self.subTest(body=body):
                self.client.process.stdin.write(b'Content-Length: ' + str(len(body)).encode() + b'\r\n\r\n' + body)
                self.client.process.stdin.flush()
                answer = self.client.next()
                while answer.get('type') != 'response':
                    self.client.events.append(answer)
                    answer = self.client.next()
                self.assertFalse(answer['success'])
                self.assertIn('invalid request', answer['message'])
                self.assertEqual((answer['request_seq'], answer['command']), (sequence, command))
        self.assertIn('threads', self.client.request('threads'))
        self.assertIsNone(self.client.process.poll())

    def test_http_client_scope(self):
        path = self.source('http-scope.nra', """import Std.Program as program;
let App = module:program.Entry (
    export override let main = func(args: string[]) -> program.ExitCode {
        return program.ExitCode.Ok;
    };
);
""")
        for grant in ({}, [True], "http://127.0.0.1"):
            with self.subTest(grant=grant):
                result = self.client.request('launch', {'program': str(path), 'cwd': str(self.root),
                                                        'capabilities': {'http_client': grant}}, success=False)
                self.assertIn('capabilities.http_client must be a boolean or an array of origin strings', result['message'])
        self.launch(path, capabilities={'http_client': []})
        self.client.request('configurationDone')
        self.assertEqual(self.client.event('exited')['exitCode'], 0)
        self.client.event('terminated')

    def test_pause_and_disconnect_in_running_loop(self):
        path = self.source('loop.nra', '''import Std.Program as program;
let App = module:program.Entry (
    export override let main = func(args: string[]) -> program.ExitCode {
        let counter: int32 = 0;
        while (true) { counter += 1; }
        return program.ExitCode.Ok;
    };
);
''')
        self.launch(path)
        self.client.request('configurationDone')
        time.sleep(.02)
        self.client.request('pause', {'threadId': 1})
        self.assertEqual(self.client.event('stopped')['reason'], 'pause')
        self.assertTrue(self.frame())
        started = time.monotonic()
        self.client.request('disconnect')
        self.client.process.wait(timeout=5)
        self.assertLess(time.monotonic() - started, 5)


if __name__ == '__main__':
    # The slowest tests are listed (Python 3.12 and later): the Windows debug build runs this file for minutes.
    unittest.main(**({'durations': 10} if sys.version_info >= (3, 12) else {}))
