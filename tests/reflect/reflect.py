#!/usr/bin/env python3
"""Std.Reflect across builds and the NeuraIR boundary (docs/design/Reflect030.md,
edge cases 11 and 12, and the gate).

Each `programs/<name>.nra` with `<name>.expected` is built from source,
unoptimized, from a `.nir` module (optimized and not), and without a source
map, and run at the default tier and at tier 0: the output must be the
expected one. An image built from `.nir` must equal the image built from
source byte for byte, and two builds of one program must be identical
(descriptors are deterministic). A tagged record and class compiled to a
`.nir` module are reflected by a program that imports the module: the tags
and the round trip survive the boundary.

The universe holds no type a program cannot name (Reflect030.md, The
descriptor model): programs that together import every public module of the
standard library list their universes, and other programs must name each
library type of those lists with `nameof` through a public import or a public
alias. No seal of the library has a public alias, which would make it
nameable.

Usage: reflect.py <neura>
"""
import os
import pathlib
import platform
import re
import subprocess
import sys
import tempfile
import threading
import unittest
from concurrent.futures import ThreadPoolExecutor

NEURA = pathlib.Path(sys.argv[1]).resolve()
PROGRAMS = pathlib.Path(__file__).resolve().parent / 'programs'
STDLIB = pathlib.Path(__file__).resolve().parents[2] / 'stdlib'
# Std.DynamicForeign and the modules over it cannot share an image with tasks
# (E0604), so they are walked in a program of their own.
FOREIGN = ('Std.DynamicForeign', 'Std.Reflect.Ffi')

LIBRARY = '''
export let Accounts = module (
    export const Owner = record (name: string, age: int32);
    export let Account = class (
        export let owner: Owner? = nil;
        .SerialName("total")
        export let balance: int64 = 0;
        .Sensitive
        export let pin: string = "0000";
        export let init = func { };
    );
);
'''

APP = '''
import Std.Io.Console as console;
import Std.Program as program;
import {source} as accounts;
import Std.Reflect.Codec.JsonBridge as bridge;
import Std.Reflect.Type.TypeDescriptor as types;
import Std.Reflect.Dynamic.Variant as variants;

export let Main = module : program.Entry (
    let pin_tag = func(described: types.TypeDescriptor) -> string {{
        const pin = described.field("pin");
        if (pin == nil) {{
            return "none";
        }}
        return pin.attributes[0].name;
    }};

    export let main = func(args: string[]) -> program.ExitCode {{
        let account = new accounts.Account();
        account.owner = accounts.Owner("Ada", 36);
        account.balance = 12;
        let text = bridge.encode(variants.of(account));
        console.print_line(text);
        let back: accounts.Account = bridge.decode_as<accounts.Account>(text);
        console.print_line((back.owner?.to_string() ?? "nil") + " " + back.balance.to_string());
        let described = types.of<accounts.Account>();
        console.print_line(described.qualified_name + " " + pin_tag(described));
        return program.ExitCode.Ok;
    }};
);
'''

APP_EXPECTED = ('{"owner":{"name":"Ada","age":36},"total":12,"pin":"<redacted>"}\n'
                'Accounts.Owner(name: Ada, age: 36) 12\n'
                'Accounts.Account Sensitive\n')


# The limits of one command are there to stop a hang. They follow
# NEURA_TEST_TIMEOUT_SCALE, which comes from CMake (docs/ContinuousIntegration.md):
# under the sanitizers on a loaded runner the build of one small program has
# passed 300 seconds.
TIMEOUT_SCALE = int(os.environ.get('NEURA_TEST_TIMEOUT_SCALE', '1'))
COMMAND_TIMEOUT = 300 * TIMEOUT_SCALE
# A build or check that imports a large part of the public modules lowers most
# of the library, which takes minutes on a loaded runner, and under the sanitizers has passed
# 900 seconds.
WHOLE_LIBRARY_TIMEOUT = 900 * TIMEOUT_SCALE


# The tests run at the same time (AtOnce), and at most this many compilers and programs with them: CTest reserves
# as many processors.
PROCESSES = threading.BoundedSemaphore(4)


def execute(command, cwd=None, timeout=COMMAND_TIMEOUT, **env):
    with PROCESSES:
        return subprocess.run(command, capture_output=True, text=True, timeout=timeout, cwd=cwd,
                              env={'NEURA_GPU': 'off', 'PATH': '/usr/bin:/bin', **env})


def run(*arguments, cwd=None, timeout=COMMAND_TIMEOUT):
    return execute([str(NEURA), *arguments], cwd=cwd, timeout=timeout)


def module_path(name):
    """The file of a module name, as the source loader maps it."""
    out, component = [], 0
    for i, c in enumerate(name):
        if c == '.':
            out.append('/')
            component = i + 1
        elif c.isupper():
            followed = i + 1 < len(name) and name[i + 1].islower()
            if i > component and (not name[i - 1].isupper() or followed) and name[i - 1] != '_':
                out.append('-')
            out.append(c.lower())
        else:
            out.append('-' if c == '_' else c)
    return ''.join(out) + '.nra'


def module_name(path):
    """std/core/string-builder.nra is Std.Core.StringBuilder."""
    return '.'.join(''.join(word[:1].upper() + word[1:] for word in part.split('-'))
                    for part in path[:-len('.nra')].split('/'))


def internal_path(path):
    parts = path.split('/')
    return 'internal' in parts[:-1] or parts[-1] == 'internal.nra'


def at_once(function, items):
    """`function` of each item, in order, called at the same time. An assertion that fails in a call is raised
    here; subTest belongs in the caller, since a test keeps its state for one thread."""
    with ThreadPoolExecutor(16) as pool:
        return list(pool.map(function, items))


class AtOnce(unittest.TestSuite):
    """Runs its tests at the same time, each with a result of its own, and adds those up in order."""

    def run(self, result, debug=False):
        def run_one(test):
            own = unittest.TestResult()
            test(own)
            return own
        for own in at_once(run_one, self):
            result.testsRun += own.testsRun
            result.failures += own.failures
            result.errors += own.errors
            result.skipped += own.skipped
        return result


class SourceBuilds:
    """The image of each program built from source with the default options, built once for the tests that need it."""

    def __init__(self):
        self.lock = threading.Lock()
        self.images = {}

    def image(self, source):
        with self.lock:
            entry = self.images.setdefault(source, [threading.Lock(), None])
        with entry[0]:
            if entry[1] is None:
                entry[1] = build_source(source)
            return entry[1]


SOURCE_BUILDS = SourceBuilds()


def build_source(source):
    with tempfile.TemporaryDirectory() as scratch:
        image = pathlib.Path(scratch) / (source.stem + '.nvr')
        result = run('build', str(source), '-o', str(image))
        if result.returncode != 0:
            raise AssertionError(f'{source.name}: {result.stderr}')
        return image.read_bytes()


def slices(items, count):
    """`items` in `count` runs of neighbours whose lengths differ by at most one."""
    return [items[len(items) * i // count:len(items) * (i + 1) // count] for i in range(count)]


def public_modules():
    """Every module a program can import (E0702 refuses the others)."""
    names = []
    for file in sorted((STDLIB / 'std').rglob('*.nra')):
        path = file.relative_to(STDLIB).as_posix()
        name = module_name(path)
        if not internal_path(path) and module_path(name) == path:
            names.append(name)
    return names


def public_aliases():
    """(module, declaration) -> (module, alias) for each exported alias of a public module."""
    result = {}
    for file in (STDLIB / 'std').rglob('*.nra'):
        path = file.relative_to(STDLIB).as_posix()
        if internal_path(path):
            continue
        text = file.read_text(encoding='utf-8')
        # An import statement binds its alias, or its path's last segment.
        imports = {}
        for imported, alias in re.findall(r'^import ([\w.]+)(?: as (\w+))?;', text, re.M):
            imports[alias or imported.rsplit('.', 1)[-1]] = imported
        for alias, binding, name in re.findall(r'^\s+export let (\w+) = (\w+)\.(\w+);', text, re.M):
            if binding in imports:
                result.setdefault((imports[binding], name), (module_name(path), alias))
    return result


BUILTIN_NAMES = {'func', 'void', 'any', 'class', 'nil', 'List', 'string', 'bool', 'int8', 'int16', 'int32', 'int64',
                 'uint8', 'uint16', 'uint32', 'uint64', 'float16', 'bfloat16', 'float32', 'float64'}

def public_names():
    """The names of the exported declarations of the public modules."""
    names = set()
    for file in (STDLIB / 'std').rglob('*.nra'):
        if not internal_path(file.relative_to(STDLIB).as_posix()):
            names.update(re.findall(r'export (?:(?:static|override|sealed|synchronized|extension) )*(?:let|const)(?:\.\w+)? (\w+)\b',
                                    file.read_text(encoding='utf-8')))
    return names


WALK = '''
export let Main = module:program.Entry (
    export let main = func(args: string[]) -> program.ExitCode {
        for (let i: int = 0; i < registry.count(); i++) {
            console.print_line(registry.at(i).identity);
        }
        return program.ExitCode.Ok;
    };
);
'''


SEAL_IMPORT = '''import Std.Program as program;
import {module} as sealing;
export let Main = module:program.Entry (
    export let main = func(args: string[]) -> program.ExitCode {{
        let seal = sealing.Seal.Library;
        return program.ExitCode.Ok;
    }};
);
'''

# Imports the public types whose constructors take a shared seal, and prints any seal descriptor, each constructor
# with a parameter named seal, and the constructors of each Pending instance.
SEAL_WALK = '''import Std.Io.Console as console;
import Std.Program as program;
import Std.Reflect.Core.TypeRegistry as registry;
import Std.Concurrent.Pending as pending;
import Std.Net.Quic.QuicConnection as quic_connection;
import Std.Net.Quic.QuicEndpoint as quic_endpoint;
import Std.Net.Quic.QuicStream as quic_stream;

let held: List<pending.Pending<int>> = new;

export let Main = module:program.Entry (
    export let main = func(args: string[]) -> program.ExitCode {
        console.print_line("held " + held.length.to_string());
        for (let i: int = 0; i < registry.count(); i++) {
            last d = registry.at(i);
            if (d.identity.contains("Seal")) {
                console.print_line("seal type: " + d.identity);
            }
            if (d.identity.contains("@std/std/concurrent/pending.nra")) {
                console.print_line("pending: " + d.identity + " constructors " + d.constructors.length.to_string());
            }
            for (let c in d.constructors) {
                for (let p in c.parameters) {
                    if (p.name == "seal") {
                        console.print_line(d.qualified_name + " " + c.to_string());
                    }
                }
            }
        }
        return program.ExitCode.Ok;
    };
);
'''


# A program's own enum with the shape of the standard optional, and one of another shape. The compiler flags the
# descriptor of `T?` alone (Reflect030.md, the descriptor line format), so both are enums to the codecs, the walk
# and `is_nil`; a forged image that flags them gives a lookalike the optional's JSON shape, and an enum of another
# shape nothing.
LOOKALIKE = r"""import Std.Io.Console as console;
import Std.Program as program;
import Std.Reflect.Codec.JsonBridge as bridge;
import Std.Reflect.Codec.SchemaBuilder as schemas;
import Std.Reflect.Codec.Walk as walks;
import Std.Reflect.Dynamic.Variant as variants;
import Std.Reflect.Type.TypeDescriptor as types;
import * from Std.Core.Result;

const Optional = enum<T> (None, Some(T));
const Mode = enum (Fast, Slow);

let Holder = class (
    export let mine: Optional<int32> = Optional<int32>.Some(3);
    export let empty: Optional<int32> = Optional<int32>.None;
    export let mode: Mode = Mode.Slow;
);

let Paths = class implements walks.ReflectVisitor (
    export let seen: string = "";
    export let enter = func(path: string, value: variants.Variant, control: walks.WalkControl) -> walks.WalkControl {
        seen += " " + path + (if (value.is_nil()) ":nil" else "");
        return walks.WalkControl.Continue;
    };
    export let leave = func(path: string, value: variants.Variant) { };
);

let App = module:program.Entry (
    export let main = func(args: string[]) -> program.ExitCode {
        console.print_line(types.of<Optional<int32>>().standard_optional.to_string() + " " +
            types.of<Mode>().standard_optional.to_string() + " " + types.of<int32?>().standard_optional.to_string());
        console.print_line(variants.of(Optional<int32>.None).is_nil().to_string() + " " +
            variants.of(Mode.Fast).is_nil().to_string());
        console.print_line(bridge.encode(variants.of(new Holder())));
        match (bridge.decode("{\"mine\":{\"variant\":\"None\"},\"mode\":{\"variant\":\"Fast\"}}", types.of<Holder>())) {
            Result.Ok(value) => {
                last back = value.get<Holder>();
                console.print_line(variants.of(back.mine).variant_index().to_string() + " " + back.mode.to_string());
            },
            Result.Err(problem) => {
                console.print_line(problem.to_string());
            },
        }
        console.print_line(schemas.json_schema_text(types.of<Holder>()));
        last paths = new Paths();
        new walks.WalkEngine().walk(variants.of(new Holder()), paths);
        console.print_line(paths.seen);
        return program.ExitCode.Ok;
    };
);
"""

LOOKALIKE_EXPECTED = (
    'false false true\n'
    'false false\n'
    '{"mine":{"variant":"Some","payload":[3]},"empty":{"variant":"None"},"mode":{"variant":"Slow"}}\n'
    '0 Fast\n')

# The same image with the flag forged on both enums' descriptors: the lookalike is read and written as `int32?`,
# its `None` is nil, and its schema is the optional's; Mode, whose shape is not the optional's, is unchanged.
# The compiler recorded `empty`'s default, the lookalike's None, as a present value (field.default true), so the
# absent `empty` is written as null, which reads back as nil.
LOOKALIKE_FORGED = (
    'true true true\n'
    'true false\n'
    '{"mine":3,"empty":null,"mode":{"variant":"Slow"}}\n'
    'Custom(reflect.json.type: $.mine: an object is not a int32)\n')

# A project module at a path that ends as the library's optional does.
IMITATION = """export let Optional = module (
    export const Optional = enum<T> (None, Some(T));
);
"""

IMITATION_APP = """import Std.Io.Console as console;
import Std.Program as program;
import Std.Reflect.Codec.JsonBridge as bridge;
import Std.Reflect.Dynamic.Variant as variants;
import Std.Reflect.Type.TypeDescriptor as types;
import Optional as fake;

let App = module:program.Entry (
    export let main = func(args: string[]) -> program.ExitCode {
        last value = fake.Optional<int>.None;
        console.print_line(types.of_value(value).identity + " " + types.of_value(value).standard_optional.to_string() +
            " " + variants.of(value).is_nil().to_string() + " " + bridge.encode(variants.of(value)));
        return program.ExitCode.Ok;
    };
);
"""

# Field defaults across a .nir module (FieldInfo.has_default): a header component's default and a field initializer
# keep their members optional in JSON, and a component without one stays required.
DEFAULTS_LIBRARY = """export let Shapes = module (
    export let Box = class (export width: int = 3, export height: int) (
        export let label: string = "box";
    );
);
"""

DEFAULTS_APP = """import Std.Io.Console as console;
import Std.Program as program;
import Std.Reflect.Codec.JsonBridge as bridge;
import Std.Reflect.Type.TypeDescriptor as types;
import {source} as shapes;

let App = module:program.Entry (
    export let main = func(args: string[]) -> program.ExitCode {{
        last box: shapes.Box = bridge.decode_as<shapes.Box>("{{\\"height\\":2}}");
        console.print_line(box.width.to_string() + " " + box.height.to_string() + " " + box.label);
        for (let field in types.of<shapes.Box>().fields) {{
            console.print_line(field.name + " " + field.has_default.to_string());
        }}
        console.print_line(bridge.decode(\"{{}}\", types.of<shapes.Box>()).to_string());
        return program.ExitCode.Ok;
    }};
);
"""


class ReflectBoundaryTests(unittest.TestCase):
    def test_programs_in_every_build(self):
        programs = sorted(PROGRAMS.glob('*.expected'))
        self.assertGreaterEqual(len(programs), 3)
        with tempfile.TemporaryDirectory() as scratch:
            scratch = pathlib.Path(scratch)

            def emit(expected):
                source = expected.with_suffix('.nra')
                result = run('emit-ir', str(source), '-o', str(scratch / (source.name + '.nir')))
                self.assertEqual(result.returncode, 0, result.stderr)

            def build_and_run(case):
                expected, build = case
                source = expected.with_suffix('.nra')
                module = scratch / (source.name + '.nir')
                image = scratch / (source.name + '.' + build + '.nvr')
                if build == 'source':
                    image.write_bytes(SOURCE_BUILDS.image(source))
                else:
                    arguments = {'unoptimized': ['--no-optimize', str(source)], 'nir': [str(module)],
                                 'nir-unoptimized': ['--no-optimize', str(module)],
                                 'stripped': ['--no-source-map', str(source)]}[build]
                    result = run('build', *arguments, '-o', str(image))
                    self.assertEqual(result.returncode, 0, result.stderr)
                return image, [(tier, run('run', *tier, str(image))) for tier in ([], ['--tier=0'])]

            at_once(emit, programs)
            cases = [(expected, build) for expected in programs
                     for build in ('source', 'unoptimized', 'nir', 'nir-unoptimized', 'stripped')]
            images = {}
            for (expected, build), (image, results) in zip(cases, at_once(build_and_run, cases)):
                images[expected, build] = image.read_bytes()
                for tier, result in results:
                    with self.subTest(program=expected.stem, build=build, tier=tier):
                        self.assertEqual(result.returncode, 0, result.stderr)
                        self.assertEqual(result.stdout, expected.read_text())
            for expected in programs:
                self.assertEqual(images[expected, 'source'], images[expected, 'nir'], expected.stem)
                self.assertEqual(images[expected, 'unoptimized'], images[expected, 'nir-unoptimized'], expected.stem)

    def test_reading_a_function_value_dynamically_traps(self):
        # Before, a program whose universe had a function-typed field or element did not build when it read any
        # field or element dynamically; now it builds, and only the read of the function value traps.
        source = '''import Std.Io.Console as console;
import Std.Program as program;
import Std.Reflect.Dynamic.Variant as variants;
let Button = class (export press: func() -> int32);
let App = module:program.Entry (
    export let main = func(args: string[]) -> program.ExitCode {
        console.print_line("before");
        let read = variants.of(new Button(func -> int32 => 1)).field_named("press");
        console.print_line("after");
        return program.ExitCode.Ok;
    };
);
'''
        with tempfile.TemporaryDirectory() as scratch:
            directory = pathlib.Path(scratch)
            (directory / 'press.nra').write_text(source)
            result = run('build', 'press.nra', '-o', 'press.nvr', cwd=directory)
            self.assertEqual(result.returncode, 0, result.stderr)
            for tier in ([], ['--tier=0']):
                with self.subTest(tier=tier):
                    result = run('run', *tier, 'press.nvr', cwd=directory)
                    self.assertNotEqual(result.returncode, 0)
                    self.assertEqual(result.stdout, 'before\n')
                    self.assertIn('reflection: a value of type func() -> int32 cannot be held dynamically',
                                  result.stderr)

    def test_calls_that_take_or_give_a_function_value_trap(self):
        # A method that returns a function is not invocable, and an interface method that takes one cannot be
        # called through a proxy: each call traps naming the method, as the descriptor says.
        cases = {
            'invoke': ('''import Std.Io.Console as console;
import Std.Program as program;
import Std.Reflect.Dynamic.Variant as variants;
let Button = class (export press: func() -> int32) (
    export let handler = func -> func() -> int32 => press;
);
let App = module:program.Entry (
    export let main = func(args: string[]) -> program.ExitCode {
        console.print_line("before");
        let result = variants.of(new Button(func -> int32 => 1)).invoke_named("handler", new);
        console.print_line("after");
        return program.ExitCode.Ok;
    };
);
''', 'reflection: method handler of Button cannot be invoked dynamically'),
            'proxy': ('''import Std.Io.Console as console;
import Std.Program as program;
import Std.Reflect.Proxy.DynamicProxy as proxies;
import Std.Reflect.Dynamic.Variant as variants;
let Clicks = interface (
    export let on_click = func(handler: func() -> int32) -> int32;
);
let Recorder = class implements proxies.InvocationHandler (
    export let invoke = func(context: proxies.MethodCallContext) -> variants.Variant => variants.of(1 as int32);
);
let App = module:program.Entry (
    export let main = func(args: string[]) -> program.ExitCode {
        let clicks: Clicks = proxies.create<Clicks>(new Recorder());
        console.print_line("before");
        let result = clicks.on_click(func -> int32 => 1);
        console.print_line("after");
        return program.ExitCode.Ok;
    };
);
''', 'reflection: Clicks.on_click cannot be called through a proxy'),
        }
        for name, (source, message) in cases.items():
            with self.subTest(case=name), tempfile.TemporaryDirectory() as scratch:
                directory = pathlib.Path(scratch)
                (directory / 'call.nra').write_text(source)
                result = run('build', 'call.nra', '-o', 'call.nvr', cwd=directory)
                self.assertEqual(result.returncode, 0, result.stderr)
                for tier in ([], ['--tier=0']):
                    with self.subTest(tier=tier):
                        result = run('run', *tier, 'call.nvr', cwd=directory)
                        self.assertNotEqual(result.returncode, 0)
                        self.assertEqual(result.stdout, 'before\n')
                        self.assertIn(message, result.stderr)

    def test_dynamic_access_beside_function_types_in_every_tier(self):
        # Before, a class with a function-typed field or a method with a function in its signature made the whole
        # program fail to build ("type ... is not assignable to type ...") once it read a field or invoked a method
        # dynamically, as every program that imports Std.Ui did. The other members read, write and invoke; a read of
        # the function field and an invoke of the method that takes and returns a function trap naming them.
        source = '''import Std.Io.Console as console;
import Std.Program as program;
import Std.Reflect.Type.TypeDescriptor as types;
import Std.Reflect.Dynamic.Variant as variants;
{ui}
let Shape = class (
    export let callback: func() -> void = new func {{}};
    export let number: int32 = 1;
    export let apply = func(f: func(int32) -> int32) -> func(int32) -> int32 => f;
    export let twice = func(n: int32) -> int32 => n * 2;
    export let init = func {{}};
);
let App = module:program.Entry (
    export let main = func(args: string[]) -> program.ExitCode {{
        last shape = variants.of(new Shape());
        console.print_line("number " + shape.field_named("number").to_string());
        console.print_line("twice " + shape.invoke_named("twice", new([variants.of(3 as int32)])).to_string());
        shape.set_field_named("number", variants.of(5 as int32));
        console.print_line("set " + shape.field_named("number").to_string());
        console.print_line("callback dynamic " + (types.of<Shape>().field("callback")?.dynamic ?? true).to_string() +
            ", apply invocable " + (types.of<Shape>().method("apply")?.invocable ?? true).to_string());
        if (args.length > 0 && args[0] == "read") {{
            let read = shape.field_named("callback");
        }} else {{
            let result = shape.invoke_named("apply", new);
        }}
        console.print_line("after");
        return program.ExitCode.Ok;
    }};
);
'''
        stdout = 'number 1\ntwice 6\nset 5\ncallback dynamic false, apply invocable false\n'
        traps = {'read': 'reflection: a value of type func() -> void cannot be held dynamically',
                 'invoke': 'reflection: method apply of Shape cannot be invoked dynamically'}
        eager = {'NEURA_TIER_EAGER': '1'}
        verify = {**eager, 'NEURA_TIER3_VERIFY': '1'}
        modes = {'tier 0': (['--tier=0', '--jit=off'], {}),
                 'tier 1': (['--tier=1', '--jit=off'], eager),
                 'tier 2 interpreter': (['--tier=2', '--jit=off'], eager),
                 'tier 3 interpreter': (['--tier=2', '--jit=off'], {**verify, 'NEURA_TIER3': 'interp'})}
        native = sys.platform == 'linux' and platform.machine().lower() in ('x86_64', 'amd64')
        if native:
            modes['tier 2 native'] = (['--tier=2', '--jit=on'], eager)
            modes['tier 3 native'] = (['--tier=2', '--jit=on'], {**verify, 'NEURA_TIER3': 'native'})

        def run_modes(case):
            directory, ui = case
            directory.mkdir()
            (directory / 'shape.nra').write_text(source.format(ui=ui))
            result = run('build', 'shape.nra', '-o', 'shape.nvr', cwd=directory)
            self.assertEqual(result.returncode, 0, result.stderr)
            commands = {mode: ([str(NEURA), 'run', '--runtime=off', *flags, 'shape.nvr', '--'], env)
                        for mode, (flags, env) in modes.items()}
            if native:
                result = run('build', '--native', 'shape.nvr', '-o', 'shape', cwd=directory)
                self.assertEqual(result.returncode, 0, result.stderr)
                commands['native executable'] = ([str(directory / 'shape')], {**verify, 'NEURA_TIER3': 'native'})
            return at_once(lambda run: (run, execute([*commands[run[0]][0], run[1]], cwd=directory,
                                                     **{'NEURA_TIER3': 'off', **commands[run[0]][1]})),
                           [(mode, case) for mode in commands for case in traps])

        with tempfile.TemporaryDirectory() as scratch:
            programs = {'alone': '', 'with Std.Ui': 'import Std.Ui as ui;'}
            directories = [(pathlib.Path(scratch) / str(i), ui) for i, ui in enumerate(programs.values())]
            for linked, results in zip(programs, at_once(run_modes, directories)):
                for (mode, case), result in results:
                    with self.subTest(program=linked, mode=mode, case=case):
                        self.assertNotEqual(result.returncode, 0, result.stderr)
                        self.assertEqual(result.stdout, stdout)
                        self.assertIn(traps[case], result.stderr)

    def test_builds_are_deterministic(self):
        sources = sorted(PROGRAMS.glob('*.nra'))
        for source, first, second in zip(sources, at_once(SOURCE_BUILDS.image, sources),
                                         at_once(build_source, sources)):
            self.assertEqual(first, second, source.name)

    def test_reflection_across_a_nir_module(self):
        with tempfile.TemporaryDirectory() as scratch:
            directory = pathlib.Path(scratch)
            (directory / 'accounts.nra').write_text(LIBRARY)
            result = run('emit-ir', 'accounts.nra', '-o', 'accounts.nir', cwd=directory)
            self.assertEqual(result.returncode, 0, result.stderr)
            for name, source, inputs in (('source', 'Accounts', ['accounts.nra']),
                                         ('nir', '"accounts.nir".Accounts', [])):
                with self.subTest(module=name):
                    app = directory / ('app-' + name + '.nra')
                    app.write_text(APP.format(source=source))
                    image = directory / (app.stem + '.nvr')
                    result = run('build', app.name, *inputs, '-o', image.name, cwd=directory)
                    self.assertEqual(result.returncode, 0, result.stderr)
                    result = run('run', image.name, cwd=directory)
                    self.assertEqual(result.returncode, 0, result.stderr)
                    self.assertEqual(result.stdout, APP_EXPECTED)

    def test_the_universe_holds_only_types_a_program_can_name(self):
        modules = public_modules()
        self.assertGreater(len(modules), 300)
        aliases = public_aliases()
        exported = public_names()
        foreign = [m for m in modules if m.startswith(FOREIGN)]
        others = [m for m in modules if not m.startswith(FOREIGN)]
        # Neighbours in the list share most of what they import, so the slices together cost less than one program
        # with all of the modules, and their universes together are its universe.
        walks = [(1, foreign)] + [(0, part) for part in slices(others, 8)]
        with tempfile.TemporaryDirectory() as scratch:
            directory = pathlib.Path(scratch)

            def universe(numbered):
                number, (_, part) = numbered
                walk = directory / f'walk{number}.nra'
                walk.write_text('import Std.Io.Console as console;\nimport Std.Program as program;\n'
                                'import Std.Reflect.Core.TypeRegistry as registry;\n' +
                                ''.join(f'import {m} as m{i};\n' for i, m in enumerate(part)) + WALK)
                image = directory / f'walk{number}.nvr'
                result = run('build', str(walk), '-o', str(image), timeout=WHOLE_LIBRARY_TIMEOUT)
                self.assertEqual(result.returncode, 0, result.stderr)
                result = run('run', str(image))
                self.assertEqual(result.returncode, 0, result.stderr)
                return result.stdout.splitlines()

            identities = [{}, {}]
            for (group, _), found in zip(walks, at_once(universe, enumerate(walks))):
                identities[group].update(dict.fromkeys(found))
            checks = []
            for index, group in enumerate(identities):
                # Every library type, named through a public import: a generic
                # instance by its generic declaration, a declaration of an
                # internal module through the public alias that re-exports it.
                names = []
                for identity in group:
                    if '@std/' not in identity:
                        continue
                    qualified, path = identity.split(':', 1)[1].rsplit('@std/', 1)
                    parts = qualified.split('<', 1)[0].split('.')
                    # An optional is named as written, `T?`: its generic
                    # declaration is the library's Optional.
                    if qualified.endswith('?'):
                        parts = ['Optional', 'Optional']
                    module = module_name(path)
                    if internal_path(path):
                        found = aliases.get((module, parts[1])) if len(parts) > 1 else None
                        self.assertIsNotNone(found, f'{identity}: no public name')
                        module, parts = found[0], [None, found[1]] + parts[2:]
                    names.append((module, '.'.join(parts[1:]), identity))
                self.assertGreater(len(names), 30 if index else 500)
                # A function type has no declaration of its own, and the types
                # it names need not be in the universe: each must be the name
                # of an exported declaration of a public module.
                for identity in group:
                    if identity.startswith('12:'):
                        for word in set(re.findall(r'[A-Za-z_]\w*', identity[3:])) - BUILTIN_NAMES:
                            self.assertIn(word, exported, identity)
                checks += [names] if index else slices(sorted(names), 4)

            def check(numbered):
                number, names = numbered
                imports = {module: f'm{i}' for i, module in enumerate(dict.fromkeys(module for module, _, _ in names))}
                source = directory / f'names{number}.nra'
                source.write_text(''.join(f'import {m} as {b};\n' for m, b in imports.items()) +
                                  ''.join(f'let n{i} = nameof({imports[module]}.{name}); // {identity}\n'
                                          for i, (module, name, identity) in enumerate(names)))
                result = run('check', str(source), timeout=WHOLE_LIBRARY_TIMEOUT)
                self.assertEqual(result.returncode, 0, result.stderr)

            at_once(check, enumerate(checks))

    def test_no_seal_has_a_public_alias(self):
        seals = 0
        for file in (STDLIB / 'std').rglob('*.nra'):
            path = file.relative_to(STDLIB).as_posix()
            text = file.read_text(encoding='utf-8')
            seals += len(re.findall(r'^\s+const Seal = enum', text, re.M))
            # No file re-exports a seal under any name: an exported alias whose right side ends in `.Seal`. This
            # covers the shared seals of Std.Concurrent.Internal.Started and Std.Net.Quic.Internal.HostCalls too.
            self.assertNotRegex(text, r'export let \w+ = (\w+\.)?Seal\s*;', path)
            # A seal that several library files share is exported from a module with an `internal` path component,
            # which a program cannot import (E0702), whose declarations a .nir program body cannot name (the
            # lowered-IR visibility rule), and whose types reflection leaves out. Everywhere else a seal stays
            # private to its module.
            if not internal_path(path):
                self.assertNotRegex(text, r'export let Seal\b', path)
        self.assertGreaterEqual(seals, 8)

    def test_a_program_cannot_obtain_a_shared_seal(self):
        with tempfile.TemporaryDirectory() as scratch:
            directory = pathlib.Path(scratch)
            for module in ('Std.Concurrent.Internal.Started', 'Std.Net.Quic.Internal.HostCalls'):
                with self.subTest(module=module):
                    source = directory / 'imports.nra'
                    source.write_text(SEAL_IMPORT.format(module=module))
                    result = run('build', str(source), '-o', str(directory / 'imports.nvr'))
                    self.assertNotEqual(result.returncode, 0, result.stdout)
                    self.assertIn('E0702', result.stderr)
            source = directory / 'seals.nra'
            source.write_text(SEAL_WALK)
            image = directory / 'seals.nvr'
            result = run('build', str(source), '-o', str(image))
            self.assertEqual(result.returncode, 0, result.stderr)
            result = run('run', str(image))
            self.assertEqual(result.returncode, 0, result.stderr)
            lines = result.stdout.splitlines()
            # Neither seal has a descriptor.
            self.assertEqual([line for line in lines if line.startswith('seal type: ')], [])
            # Each QUIC handle's constructor is listed with its seal parameter's type withheld, so it cannot be
            # called dynamically; Pending strips its members, so reflection lists no constructor of it at all.
            for handle in ('QuicConnection', 'QuicEndpoint', 'QuicStream'):
                self.assertTrue(any(line.startswith(f'{handle}.{handle} init(seal: ?,') for line in lines), lines)
            pending = [line for line in lines if line.startswith('pending: ')]
            self.assertTrue(pending, lines)
            self.assertTrue(all(line.endswith(' constructors 0') for line in pending), pending)

    def tiers(self, image, cwd):
        """The run of `image` at tiers 0, 1 and 2: its exit status and output, the same at each tier."""
        results = {tuple(tier): run('run', *tier, image, cwd=cwd) for tier in (['--tier=0'], ['--tier=1'], ['--tier=2'])}
        outputs = {(result.returncode, result.stdout) for result in results.values()}
        self.assertEqual(len(outputs), 1, {tier: (r.returncode, r.stdout, r.stderr) for tier, r in results.items()})
        return next(iter(results.values()))

    def test_only_the_compiler_flags_the_standard_optional(self):
        with tempfile.TemporaryDirectory() as scratch:
            directory = pathlib.Path(scratch)
            (directory / 'lookalike.nra').write_text(LOOKALIKE)
            result = run('build', 'lookalike.nra', '-o', 'honest.nvr', cwd=directory)
            self.assertEqual(result.returncode, 0, result.stderr)
            honest = self.tiers('honest.nvr', directory)
            self.assertEqual(honest.returncode, 0, honest.stderr)
            lines = honest.stdout.splitlines()
            self.assertEqual('\n'.join(lines[:4]) + '\n', LOOKALIKE_EXPECTED)
            # Every field of Holder has an initializer, so no member is required.
            self.assertIn('"required":[]', lines[4])
            self.assertIn('"mine":{"$ref":', lines[4])
            self.assertEqual(lines[5], ' $ $.mine $.mine[0] $.empty $.mode')
            # The flag is the last column of a descriptor's first line: forge it on the two program enums.
            data = (directory / 'honest.nvr').read_bytes()
            forged = data
            for name in (b'Optional<int32>', b'Mode'):
                line = re.search(rb'T\t8\t' + re.escape(name) + rb'\t[^\n]*\t-\n', forged)
                self.assertIsNotNone(line, name)
                forged = forged[:line.end() - 2] + b'o' + forged[line.end() - 1:]
            self.assertNotEqual(forged, data)
            (directory / 'forged.nvr').write_bytes(forged)
            result = self.tiers('forged.nvr', directory)
            self.assertEqual(result.returncode, 0, result.stderr)
            lines = result.stdout.splitlines()
            self.assertEqual('\n'.join(lines[:4]) + '\n', LOOKALIKE_FORGED)
            self.assertIn('"mine":{"anyOf":[{"type":"null"},{"type":"integer"}]}', lines[4])
            self.assertEqual(lines[5], ' $ $.mine $.empty:nil $.mode')

    def test_a_module_at_the_optional_path_is_not_the_optional(self):
        with tempfile.TemporaryDirectory() as scratch:
            directory = pathlib.Path(scratch)
            (directory / 'std' / 'core').mkdir(parents=True)
            (directory / 'std' / 'core' / 'optional.nra').write_text(IMITATION)
            (directory / 'main.nra').write_text(IMITATION_APP)
            result = run('build', 'main.nra', 'std/core/optional.nra', '-o', 'main.nvr', cwd=directory)
            self.assertEqual(result.returncode, 0, result.stderr)
            result = self.tiers('main.nvr', directory)
            self.assertEqual(result.returncode, 0, result.stderr)
            self.assertEqual(result.stdout, '8:Optional.Optional<int32>@optional.nra false false {"variant":"None"}\n')

    def test_field_defaults_across_a_nir_module(self):
        with tempfile.TemporaryDirectory() as scratch:
            directory = pathlib.Path(scratch)
            (directory / 'shapes.nra').write_text(DEFAULTS_LIBRARY)
            result = run('emit-ir', 'shapes.nra', '-o', 'shapes.nir', cwd=directory)
            self.assertEqual(result.returncode, 0, result.stderr)
            for name, source, inputs in (('source', 'Shapes', ['shapes.nra']), ('nir', '"shapes.nir".Shapes', [])):
                with self.subTest(module=name):
                    app = directory / ('app-' + name + '.nra')
                    app.write_text(DEFAULTS_APP.format(source=source))
                    result = run('build', app.name, *inputs, '-o', app.stem + '.nvr', cwd=directory)
                    self.assertEqual(result.returncode, 0, result.stderr)
                    result = self.tiers(app.stem + '.nvr', directory)
                    self.assertEqual(result.returncode, 0, result.stderr)
                    lines = result.stdout.splitlines()
                    self.assertEqual(lines[:4], ['3 2 box', 'width true', 'height false', 'label true'])
                    self.assertIn('reflect.json.missing: $.height: missing', lines[4])


if __name__ == '__main__':
    sys.argv = sys.argv[:1]
    loader = unittest.TestLoader()
    loader.suiteClass = AtOnce
    unittest.main(testLoader=loader)
