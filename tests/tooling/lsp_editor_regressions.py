#!/usr/bin/env python3
"""Editor requests must work while a document is incomplete."""
import pathlib
import subprocess
import tempfile
import unittest

from lsp_protocol import BINARY, Client, params


class EditorRegressionTests(unittest.TestCase):
    def setUp(self):
        self.directory = tempfile.TemporaryDirectory(prefix='neura-editor-')
        self.root = pathlib.Path(self.directory.name).resolve()
        self.client = Client(self.root)
        self.sequence = 0

    def tearDown(self):
        self.client.close()
        self.directory.cleanup()

    def complete(self, marked):
        source, after = marked.split('<cursor>')
        self.sequence += 1
        path = self.root / f'edit-{self.sequence}.nra'
        self.client.open(path, source + after)
        logical_source = source.replace('\r\n', '\n').replace('\r', '\n')
        line = logical_source.count('\n')
        column = len(logical_source.rsplit('\n', 1)[-1].encode('utf-16-le')) // 2
        return self.client.request('textDocument/completion', params(path, line, column))['items']

    def labels(self, marked):
        return {item['label'] for item in self.complete(marked)}

    def test_declaration_modifiers_are_contextual(self):
        # Nothing follows 'let.': 'override' is a word before 'let' (E0273
        # retires 'let.override'), and a conversion is a conformance to
        # Convertible<T> (E0223 retires 'let.as').
        self.assertEqual(self.labels('let.<cursor>'), set())
        self.assertEqual(self.labels('let Base = module ();\nlet App = module:Base (\n let.<cursor>\n);'),
                         set())
        self.assertEqual(self.labels('let Base = class ();\nlet Child = class:Base (\n let.<cursor>\n);'),
                         set())
        self.assertEqual(self.labels('let Base = class ();\nlet Child = class:Base (\n const.<cursor>\n);'),
                         set())
        self.assertEqual(self.labels('const work = func {\n let.<cursor>\n};'), set())

    def test_std_import_paths_in_import_statements(self):
        self.assertIn('Std', self.labels('import <cursor>'))
        self.assertTrue({'Io', 'Core', 'Program'} <= self.labels('import Std.<cursor>'))
        self.assertEqual(self.labels('import Std.Io.Con<cursor>'), {'Console'})
        self.assertNotIn('Internal', self.labels('import Std.Core.<cursor>'))
        self.assertIn('Console', self.labels('import Std.Io.<cursor>'))
        self.assertEqual(self.labels('import Std.Io.Con<cursor>'), {'Console'})
        self.assertIn('Duration', self.labels('import * from Std.Time.<cursor>'))
        self.assertIn('Duration', self.labels('import { of_days } from Std.Time.<cursor>'))
        self.assertIn('Console', self.labels('import extensions from Std.Io.<cursor>'))
        self.assertNotIn('Internal', self.labels('import Std.Core.<cursor>'))
        self.assertNotIn('Console', self.labels('let from = 1;\nlet x = from Std.Io.<cursor>'))

    def test_if_initializer_completion_obeys_scope_in_an_incomplete_program(self):
        source = """const run = func -> int32 {
    if (let only_outer = true; only_outer) {
        let first = only_outer;
    } else if (let only_nested = false; only_outer || only_nested) {
        let second = only_nested;
    }
    return only_outer;
};
"""
        for anchor, expected in (
            ('true; only_', {'only_outer'}),
            ('first = only_', {'only_outer'}),
            ('false; only_', {'only_outer', 'only_nested'}),
            ('second = only_', {'only_outer', 'only_nested'}),
            ('return only_', set()),
        ):
            with self.subTest(anchor=anchor):
                marked = source.replace(anchor, anchor + '<cursor>')
                self.assertEqual(self.labels(marked) & {'only_outer', 'only_nested'}, expected)

    def test_if_initializer_shadowing_stays_in_its_branch(self):
        path = self.root / 'if-shadow.nra'
        source = """const run = func -> int32 {
    if (let current = true; current) {
        let current = 1;
        let inner = current;
    } else {
        let outer = current;
    }
    return current;
};
"""
        self.client.open(path, source)
        for use, declaration in ((3, 2), (5, 1)):
            with self.subTest(use=use):
                column = source.splitlines()[use].index('current')
                location = self.client.request('textDocument/definition', params(path, use, column))
                self.assertEqual(location['range']['start']['line'], declaration)

    def test_unsaved_project_module_import_completion(self):
        self.client.open(self.root / 'tools.nra', 'export let Tools = module ();')
        self.assertIn('Tools', self.labels('import Too<cursor>'))

    def test_module_override_candidates_include_inherited_data(self):
        source = ('let Shared = class ();\n'
                  'let Grand = module (export let inherited = func -> int => 1;);\n'
                  'let Base = module:Grand (export let needed = func -> int; export let setting = 1; '
                  'export let Thing = class (); export let View = interface (); '
                  'export const Mode = enum (One); export let Nested = module (); export let Alias = Shared; '
                  'export last last_value: int = 1; export const Limit = 2; '
                  'export const Size: int; export comptime Width: int; '
                  'let private = 2;);\n'
                  'let App = module:Base (\n export override let inherited = func -> int => 2;\n'
                  ' export override let <cursor>\n);')
        self.assertEqual(self.labels(source), {'setting', 'Alias'})
        self.assertEqual(self.labels(source.replace('override let <cursor>', 'let <cursor>')), {'needed'})
        self.assertEqual(self.labels(source.replace('override let <cursor>', 'const <cursor>')), {'needed', 'Size'})
        self.assertEqual(self.labels(source.replace('override let <cursor>', 'comptime <cursor>')), {'Width'})
        # Check the actual language boundary as well as the suggestion list:
        # fresh nominal definitions fail, while an alias preserves identity.
        path = self.root / 'override-check.nra'
        for definition in ['class ()', 'interface ()', 'enum (One)', 'module ()']:
            with self.subTest(definition=definition):
                introducer = 'const' if definition.startswith('enum') else 'let'  # An enum is closed (E0582).
                path.write_text(f'let Base = module (export {introducer} Thing = {definition};); '
                                f'let Child = module:Base (export override {introducer} Thing = {definition};);')
                result = subprocess.run([str(BINARY), 'check', str(path), '--error-format=short'],
                                        capture_output=True, text=True)
                self.assertNotEqual(result.returncode, 0)
                self.assertIn('E0913' if introducer == 'const' else 'E0502', result.stderr)
        path.write_text('let Shared = class (); let Base = module (export let Alias = Shared; '
                        'export let setting = 1;); '
                        'let Child = module:Base (export override let Alias = Shared; '
                        'export override const setting = 2;);')
        result = subprocess.run([str(BINARY), 'check', str(path)], capture_output=True, text=True)
        self.assertEqual(result.returncode, 0, result.stderr)

    def test_class_override_candidates_filter_forbidden_members(self):
        source = ('let View = interface (let required = func -> int;);\n'
                  'let Base = class (\n export let open = func -> int => 1;\n'
                  ' export const closed = func -> int => 1;\n'
                  ' export let field = 1;\n export let init = func {};\n'
                  ' export static const utility = func -> int => 1;\n'
                  ' export let generic = func<T>(value: T) -> T => value;\n'
                  ' export let overloaded = func(value: int) -> int => value or func(value: string) -> int => 1;\n'
                  ');\nlet Child = class:Base implements View (\n export override let <cursor>\n);')
        # An interface's requirement is implemented without 'override' (E0591).
        self.assertEqual(self.labels(source), {'open', 'equals', 'hash_code', 'to_string'})
        self.assertNotIn('required', self.labels(source))
        self.assertNotIn('required', self.labels('let View = interface (let required = func -> int;);\n'
                                                 'let Wider = interface:View (\n override let <cursor>\n);'))

    def test_imported_entry_requirement_and_nested_member_completion(self):
        self.assertEqual(self.labels('import Std.Program as program;\n'
                                     'let App = module:program.Entry (export override let <cursor>);'), set())
        self.assertEqual(self.labels('import Std.Program as program;\n'
                                     'let App = module:program.Entry (export let <cursor>);'), {'main'})
        self.assertIn('Ok', self.labels('import Std.Program as program;\nlet code = program.ExitCode.<cursor>;'))
        self.assertIn('print_line', self.labels('import Std.Io.Console as console;\nconsole.<cursor>'))

    def test_member_visibility_and_inheritance_during_edits(self):
        source = ('let Base = module (export let inherited = 1; let hidden = 2;);\n'
                  'let Child = module:Base (export let own = 3; let secret = 4;);\nChild.<cursor>')
        self.assertEqual(self.labels(source), {'inherited', 'own'})
        self.assertEqual(self.labels('let M = module (let hidden = 1; M.<cursor>);'), {'hidden'})

    def test_promoted_exports_are_unqualified_and_shadowed_names_win(self):
        (self.root / 'tools.nra').write_text('let Tools = module (export let provided = 1; let hidden = 2;);')
        self.assertIn('provided', self.labels('import * from Tools;\nlet copy = prov<cursor>;'))
        self.assertNotIn('hidden', self.labels('import * from Tools;\nlet copy = hid<cursor>;'))
        items = self.complete('import * from Tools;\nlet provided = "local";\nlet copy = prov<cursor>;')
        self.assertEqual(len([item for item in items if item['label'] == 'provided']), 1)
        (self.root / 'other.nra').write_text('let Other = module (export let provided = 2;);')
        self.assertNotIn('provided', self.labels('import * from Tools;\nimport * from Other;\n'
                                                'let copy = prov<cursor>;'))

    def test_documentation_commands_are_rendered_in_hover_and_completion(self):
        path = self.root / 'docs.nra'
        source = ('/// @brief Doubles a number.\n/// @param[in] value The input.\n'
                  '/// @return Twice the input.\nconst twice = func(value: int) -> int => value * 2;\n'
                  'let answer = twice(2);\n')
        self.client.open(path, source)
        hover = self.client.request('textDocument/hover', params(path, 4, 15))['contents']['value']
        self.assertNotIn('@brief', hover)
        self.assertNotIn('@return', hover)
        self.assertIn('Doubles a number.', hover)
        self.assertIn('**Returns**', hover)
        documentation = self.client.request('neura/declarationDocumentation', params(path, 3, 5))
        self.assertIn('@brief', documentation['documentation']['text'])
        self.assertNotIn('@brief', next(item['documentation']['value'] for item in
                         self.client.request('textDocument/completion', params(path, 4, 18))['items']
                         if item['label'] == 'twice'))

    def test_outlines_never_expose_unnamed_symbols_or_invalid_ranges(self):
        path = self.root / 'anonymous.nra'
        source = ('const make = func -> func(int) -> int {\n'
                  ' return func(value: int) -> int => value;\n};\n'
                  'const id = func<T>(value: T) -> T => value;\n')
        self.client.open(path, source)
        def check(items):
            for item in items:
                self.assertTrue(item['name'])
                pos = lambda p: (p['line'], p['character'])
                self.assertLessEqual(pos(item['range']['start']), pos(item['selectionRange']['start']))
                self.assertLessEqual(pos(item['selectionRange']['end']), pos(item['range']['end']))
                check(item.get('children', []))
        check(self.client.request('textDocument/documentSymbol', params(path)))
        for version, text in enumerate([source[:-2], 'let App = module (export let.\n);', source], 2):
            self.client.notify('textDocument/didChange', {'textDocument': {'uri': path.as_uri(), 'version': version},
                               'contentChanges': [{'text': text}]})
            check(self.client.request('textDocument/documentSymbol', params(path)))

    def test_parameter_instance_and_class_static_members(self):
        declaration = ('let Point = class (export let value: int = 1; export let method = func {}; '
                       'export static const origin = func -> Point => new;);\n')
        self.assertEqual(self.labels(declaration + 'const work = func(point: Point) { point.<cursor> };'),
                         {'value', 'method', 'origin', 'equals', 'hash_code', 'to_string'})
        self.assertEqual(self.labels(declaration + 'Point.<cursor>'), {'origin'})
        self.assertEqual(self.labels(declaration + 'let point = new Point();\npoint.<cursor>'),
                         {'value', 'method', 'origin', 'equals', 'hash_code', 'to_string'})

    def test_wildcard_promotion_and_inner_scope_precedence(self):
        tools = self.root / 'tools'
        tools.mkdir()
        (tools / 'one.nra').write_text('let One = module (export let useful = 1;);')
        (self.root / 'outer.nra').write_text('let Outer = module (export let useful = "outer";);')
        items = self.complete('import * from Tools.*;\nlet copy = use<cursor>;')
        self.assertEqual([item['label'] for item in items], ['useful'])
        items = self.complete('import * from Outer;\nlet Inner = module ('
                              'import * from Tools.One; let copy = use<cursor>;);')
        self.assertEqual([item['label'] for item in items], ['useful'])
        self.assertIn('Zero', self.labels('import * from Std.Time.*;\nlet copy = Z<cursor>;'))

    def test_anonymous_record_parameter_members(self):
        self.assertTrue({'x', 'y'} <= self.labels('const work = func(point: record (x: int, y: int)) '
                                                '{ point.<cursor> };'))

    def test_optional_access_and_match_is_arms_while_incomplete(self):
        # docs/design/Matching030.md: members after `?.`, and types where a
        # type pattern of a `match` arm begins, in a buffer that does not parse.
        pet = 'let Pet = class (export let age: int = 0; export let name: string = "";);\n'
        self.assertTrue({'age', 'name'} <= self.labels(pet + 'const read = func(pet: Pet) { let a = pet?.<cursor> };'))
        self.assertTrue({'age', 'name'} <= self.labels(pet + 'const read = func(pet: Pet) { pet ?. <cursor> };'))
        self.assertIn('Pet', self.labels(pet + 'const read = func(value: class) { match (value) { item: <cursor>'))

    def test_pattern_bindings_hover_with_their_type_and_rename_within_their_arm(self):
        source = ('const Tree = enum (Leaf(int), Node(Tree, Tree));\n'
                  'let Shape = class ( export let sides: int = 0; );\n'
                  'const left = func(tree: Tree) -> int => match (tree) {\n'
                  '    Tree.Node(Tree.Leaf(value), _) if value > 0 => value,\n'
                  '    Tree.Leaf(value) => value,\n'
                  '    _ => 0,\n'
                  '};\n'
                  'const kind = func(v: class) -> int => match (v) {\n'
                  '    shape: Shape => shape.sides,\n'
                  '    _ => 0,\n'
                  '};\n')
        path = self.root / 'patterns.nra'
        self.client.open(path, source)
        hover = lambda line, column: self.client.request('textDocument/hover', params(path, line, column))
        self.assertIn('value: int32', hover(3, 24)['contents']['value'])
        self.assertIn('shape: Shape', hover(8, 20)['contents']['value'])
        rename = self.client.request('textDocument/rename', {**params(path, 3, 24), 'newName': 'leaf'})
        edits = rename['documentChanges'][0]['edits']
        # The binding, its guard and its result; the next arm's binding is another name.
        self.assertEqual(sorted(edit['range']['start']['line'] for edit in edits), [3, 3, 3])

    def test_narrowing_bindings_hover_with_their_type(self):
        # docs/design/Expressions030.md, Narrowing: the binding is a constant of
        # the tested type inside the if.
        source = ('let Shape = class ( export let sides: int = 0; );\n'
                  'let Circle = class : Shape ( export let radius: int = 1; );\n'
                  'const size = func(value: Shape) -> int {\n'
                  '    if (value is circle: Circle && circle.radius > 0) {\n'
                  '        return circle.radius;\n'
                  '    }\n'
                  '    return 0;\n'
                  '};\n')
        path = self.root / 'narrowing.nra'
        self.client.open(path, source)
        hover = self.client.request('textDocument/hover', params(path, 4, 17))
        self.assertIn('Circle', hover['contents']['value'])
        self.assertTrue({'radius', 'sides'} <= self.labels(source.replace('return circle.radius;', 'return circle.<cursor>;')))

    def test_interface_statics_are_only_available_on_declaring_interface(self):
        declaration = ('let I = interface (static const utility = func -> int => 1; let required = func -> int;);\n'
                       'let C = class implements I (export let required = func -> int => 1;);\n')
        self.assertEqual(self.labels(declaration + 'I.<cursor>'), {'utility'})
        self.assertEqual(self.labels(declaration + 'C.<cursor>'), set())
        self.assertEqual(self.labels(declaration + 'const work = func(item: I) { item.<cursor> };'), {'required'})

    def test_primitive_and_collection_members_during_edits(self):
        for name in ['int8', 'int16', 'int32', 'int64', 'uint8', 'uint16', 'uint32', 'uint64', 'int', 'byte']:
            labels = self.labels(f'const work = func(value: {name}) {{ value.<cursor> }};')
            self.assertTrue({'equals', 'hash_code', 'to_string', 'to_string_radix'} <= labels, (name, labels))
            self.assertNotIn('parse', labels)
            self.assertNotIn('Max', labels)
        for name in ['float16', 'float32', 'float64', 'bfloat16', 'float']:
            self.assertTrue({'to_bits', 'is_nan', 'to_string'} <=
                            self.labels(f'const work = func(value: {name}) {{ value.<cursor> }};'))
        self.assertTrue({'abs', 'parse'} <= self.labels('int32.<cursor>'))
        self.assertNotIn('Max', self.labels('int32.<cursor>'))
        self.assertIn('abs', self.labels('let count = 1;\ncount.<cursor>'))
        self.assertTrue({'byte_length', 'byte_at', 'slice', 'to_upper_case'} <=
                        self.labels('const work = func(text: string) { text.<cursor> };'))
        array = self.labels('const work = func(items: int[]) { items.<cursor> };')
        self.assertEqual(array, {'length', 'equals', 'hash_code', 'to_string'})
        listing = self.complete('const work = func(items: List<int>) { items.<cursor> };')
        self.assertEqual({item['label'] for item in listing},
                         {'length', 'version', 'append', 'remove_at', 'equals', 'hash_code', 'to_string'})
        self.assertEqual(next(item['detail'] for item in listing if item['label'] == 'remove_at'),
                         'remove_at(index: int32) -> void')
        self.assertEqual({item['label'] for item in self.complete('const work = func(items: List<int>) { items.<cursor> };')},
                         {item['label'] for item in listing})
        functions = self.labels('const work = func(items: func() -> int[]) { items.<cursor> };')
        self.assertFalse({'equals', 'hash_code', 'to_string'} & functions)

    def test_the_built_in_list_hovers_and_highlights_as_list_t(self):
        # `List<T>` is the built-in list (docs/lang/Collections.md): its
        # hover writes `List<T>`, an array's writes `T[]`, and `List` is
        # highlighted as the type `string` is.
        path = self.root / 'list-type.nra'
        source = ('const work = func(items: List<int>, grid: List<string>[], text: string) -> int {\n'
                  '    let nested: List<List<int>> = new;\n'
                  '    return items.length + grid.length + nested.length;\n'
                  '};\n')
        self.client.open(path, source)
        hover = lambda line, column: self.client.request('textDocument/hover', params(path, line, column))
        self.assertIn('items: List<int32>', hover(0, 18)['contents']['value'])
        self.assertIn('grid: List<string>[]', hover(0, 36)['contents']['value'])
        self.assertIn('nested: List<List<int32>>', hover(1, 9)['contents']['value'])
        data = self.client.request('textDocument/semanticTokens/full', params(path))['data']
        line = column = 0
        kinds = {}
        for index in range(0, len(data), 5):
            line += data[index]
            column = data[index + 1] if data[index] else column + data[index + 1]
            kinds[(line, column)] = data[index + 3]
        text = source.splitlines()[0]
        self.assertIn((0, text.index('string')), kinds)
        self.assertEqual(kinds.get((0, text.index('List'))), kinds[(0, text.index('string'))])
        self.assertEqual(kinds.get((0, text.index('List', text.index('grid')))), kinds[(0, text.index('string'))])

    def test_space_trigger_is_limited_to_inherited_member_names(self):
        def triggered(source):
            self.sequence += 1
            path = self.root / f'trigger-{self.sequence}.nra'
            before, after = source.split('<cursor>')
            self.client.open(path, before + after)
            position = params(path, before.count('\n'), len(before.rsplit('\n', 1)[-1]))
            position['context'] = {'triggerKind': 2, 'triggerCharacter': ' '}
            return self.client.request('textDocument/completion', position)['items']
        self.assertEqual(triggered('let <cursor>'), [])
        self.assertEqual(triggered('let value = 1; <cursor>'), [])
        self.assertEqual({item['label'] for item in triggered('let Base = module (export let needed = func -> int => 1;);\n'
                         'let App = module:Base (export override let <cursor>);')}, {'needed'})
        self.assertEqual({item['label'] for item in triggered('let Base = module (export let needed = func -> int;);\n'
                         'let App = module:Base (export let <cursor>);')}, {'needed'})
        self.assertEqual(triggered('let Base = module (export let needed = func -> int;);\n'
                                   'let App = module:Base (export static let <cursor>);'), [])

    def test_stdlib_hover_renders_brief(self):
        path = self.root / 'float.nra'
        source = 'import Std.Core.BFloat16 as bfloat16;\nlet small = bfloat16.MinNormal;\n'
        self.client.open(path, source)
        hover = self.client.request('textDocument/hover', params(path, 1, 24))['contents']['value']
        self.assertIn('The smallest positive normal value.', hover)
        self.assertNotIn('@brief', hover)

    def test_dot_tag_completion_uses_parser_context(self):
        for index, prefix in enumerate(('.', '.[')):
            with self.subTest(prefix=prefix):
                path = self.root / f'tags-{index}.nra'
                self.client.open(path, prefix + 'Not')
                items = self.client.request('textDocument/completion', params(path, 0, len(prefix) + 3))['items']
                self.assertIn('Note', [item['label'] for item in items])

        # The retired '#' (E0272) is not a tag opener: the answer holds no
        # tag name, and '#' does not trigger completion.
        self.assertNotIn('#', self.client.capabilities['completionProvider']['triggerCharacters'])
        for index, prefix in enumerate(('#', '#[')):
            with self.subTest(prefix=prefix):
                path = self.root / f'retired-tags-{index}.nra'
                self.client.open(path, prefix + 'Not')
                result = self.client.request('textDocument/completion', params(path, 0, len(prefix) + 3))
                labels = [item['label'] for item in result['items']]
                self.assertNotIn('Note', labels)
                self.assertNotIn('NotThreadSafe', labels)

        path = self.root / 'continued-member.nra'
        self.client.open(path, 'let Store = module (export let Notice = 1;);\n'
                               'let result = Store\n    .Not;\n')
        items = self.client.request('textDocument/completion', params(path, 2, 8))['items']
        labels = [item['label'] for item in items]
        self.assertIn('Notice', labels)
        self.assertNotIn('Note', labels)

    def test_tag_hover_shows_the_dot_sigil_only(self):
        path = self.root / 'tag-hover.nra'
        self.client.open(path, '.Deprecated\nlet A = class ();\n#Deprecated\nlet B = class ();\n')
        hover = self.client.request('textDocument/hover', params(path, 0, 2))['contents']['value']
        self.assertIn('.Deprecated', hover)
        self.assertNotIn('#Deprecated', hover)
        # A tag written with the retired '#' is presented only through E0272.
        self.assertIsNone(self.client.request('textDocument/hover', params(path, 2, 2)))

    def test_completion_ignores_strings_and_comments(self):
        self.assertEqual(self.labels('let text = "import Std.<cursor>";'), set())
        self.assertEqual(self.labels('// let.<cursor>'), set())
        self.assertEqual(self.labels('let text = "//"; // let.<cursor>'), set())
        for source in ['let text = "con<cursor>', 'let text = "import Std.<cursor>',
                       'let text = "escaped\\<cursor>', 'let text = "escaped \\" con<cursor>',
                       'let text = "// con<cursor>', 'let text = "\\q con<cursor>";',
                       'let text = "bad\\q con<cursor>',
                       '// "con<cursor>', 'let text = "closed"// con<cursor>']:
            with self.subTest(source=source):
                self.assertEqual(self.labels(source), set())
        self.assertIn('let', self.labels('let text = "//";\nl<cursor>'))
        self.assertIn('const', self.labels('let text = "closed"; con<cursor>'))
        # Right after a closed string the cursor is outside it: no word
        # follows a value, and after the statement's end words are offered.
        self.assertEqual(self.labels('let text = "closed"<cursor>'), set())
        self.assertIn('const', self.labels('let text = "closed";<cursor>'))
        for newline in ['\n', '\r', '\r\n']:
            with self.subTest(newline=repr(newline)):
                self.assertIn('const', self.labels('let text = "unfinished' + newline + 'con<cursor>'))
                self.assertIn('const', self.labels('// "comment' + newline + 'con<cursor>'))

    def test_workspace_symbols_exclude_tool_worktrees_and_build_outputs(self):
        for directory in ['.claude/worktrees/old', '.codex/worktrees/old', '.worktrees/old', 'worktrees/old',
                          'out/debug', 'build-debug', 'cmake-build-release']:
            root = self.root / directory
            root.mkdir(parents=True)
            (root / 'stale.nra').write_text('let stale = 1;')
        (self.root / 'live.nra').write_text('let live = 1;')
        results = self.client.request('workspace/symbol', {'query': ''})
        self.assertIn('live', {item['name'] for item in results})
        self.assertNotIn('stale', {item['name'] for item in results})


if __name__ == '__main__':
    unittest.main()
