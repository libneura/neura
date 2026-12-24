#!/usr/bin/env python3
"""Exercise managed pointer lifetimes, bounds, and isolation through the SDK.

usage: qualify.py NEURA [--native] [TEST...]. Without test names every test
runs, four at a time: they share nothing, and each waits for its programs.
"""

import concurrent.futures
import functools
import io
import json
import os
import pathlib
import re
import subprocess
import sys
import tempfile
import unittest

NEURA = pathlib.Path(sys.argv.pop(1)).resolve()
NATIVE = sys.argv[1:2] == ["--native"]
if NATIVE:
    sys.argv.pop(1)

MODES = [
    ("tier 0", "off", ["--tier=0", "--jit=off"]),
    ("tier 1", "off", ["--tier=1", "--jit=off"]),
    ("tier 2 interpreter", "off", ["--tier=2", "--jit=off"]),
    ("tier 3 interpreter", "interp", ["--tier=2", "--jit=off"]),
]
if NATIVE:
    MODES += [
        ("tier 2 native", "off", ["--tier=2", "--jit=on"]),
        ("tier 3 native", "native", ["--tier=2", "--jit=on"]),
    ]

POINTER = """import Std.Core.Cell as cell;
import * from Std.Core.Pointer;
"""
ENTRY = """import Std.Program as program;
import Std.Io.Console as console;
"""
FOREIGN = """import Std.DynamicForeign.FunctionDescriptor as descriptor;
import Std.DynamicForeign.ValueLayout as layouts;
import Std.DynamicForeign.MemorySegment as segments;
import Std.DynamicForeign.MethodHandle as methods;

const native = func -> methods.MethodHandle {
    return new(segments.of_address(1), descriptor.of_void(layouts.Address), -1);
};
"""


def program(body, declarations=""):
    return POINTER + ENTRY + declarations + """
let App = module:program.Entry (
    export let main = func(args: string[]) -> program.ExitCode {
""" + body + """
        return program.ExitCode.Ok;
    };
);
"""


def both_builds(test):
    """Runs a test with the optimizer on, then off: the same output and counts are expected from both."""
    @functools.wraps(test)
    def run(self):
        for flags in ((), ("--no-optimize",)):
            with self.subTest(build=flags or "optimized"):
                self.build_flags = flags
                test(self)
        self.build_flags = ()
    return run


class PointerTests(unittest.TestCase):
    build_flags = ()

    def setUp(self):
        temporary = tempfile.TemporaryDirectory(prefix="neura-pointer-")
        self.addCleanup(temporary.cleanup)
        self.path = pathlib.Path(temporary.name)
        self.source = self.path / "main.nra"
        self.image = self.path / "main.nvr"

    def command(self, *arguments, env=None):
        return subprocess.run([str(NEURA), *map(str, arguments)], cwd=self.path, env=env,
                              capture_output=True, text=True, encoding="utf-8", timeout=120)

    def build(self, source, *flags, warnings=()):
        self.source.write_text(source, encoding="utf-8")
        built = self.command("build", "--error-format=json", *flags, *self.build_flags, self.source, "-o", self.image)
        self.assertEqual(built.returncode, 0, built.stderr)
        observed = []
        for line in built.stderr.splitlines():
            if not line.startswith("{"):
                continue
            diagnostic = json.loads(line)
            if diagnostic["code"] in ("W0006", "W0007"):
                span = next(span for span in diagnostic["spans"] if span["primary"])
                offset = span["offset"]
                observed.append((diagnostic["code"], source[offset:offset + span["length"]]))
        self.assertEqual(sorted(observed), sorted(warnings), built.stderr)

    def run_modes(self, status, output="", error=None, args=(), limits=()):
        results = {}
        for name, tier3, tier_flags in MODES:
            with self.subTest(mode=name, args=args):
                env = dict(os.environ, NEURA_TIER3=tier3)
                if tier3 == "native":
                    env["NEURA_TIER3_VERIFY"] = "1"
                result = self.command("run", "--runtime=off", "--gpu=off", "--deny-native", "--stats",
                                      *tier_flags, *limits, self.image, "--", *args, env=env)
                self.assertEqual(result.returncode, status, result.stderr)
                if output is not None:
                    self.assertEqual(result.stdout, output)
                if error:
                    self.assertIn(error, result.stderr)
                results[name] = result
        return results

    def assert_counts_agree(self, results):
        pattern = re.compile(r"stats: steps (\d+), peak heap cells (\d+)", re.S)
        stats = [pattern.search(result.stderr) for result in results.values()]
        self.assertTrue(all(stats), [result.stderr for result in results.values()])
        self.assertEqual(len({item.groups() for item in stats}), 1)

    def test_retained_cell_and_primitive_reference_after_destroy(self):
        source = program('''
        let storage = cell.of<int64>(7);
        let alias = storage;
        let ptr: Pointer<int64> = new(storage);
        let borrowed: &int64 = &storage.value;
        borrowed = 12;
        console.println("{} {}", ptr.read(), storage.value);
        let other = ptr.clone();
        let readonly = ptr.as_const().clone();
        destroy storage;
        other.write(42);
        console.println("{} {} {}", ptr.read(), other.read(), readonly.read());
        if (args.length != 0) {
            if (args[0] == "borrow") {
                console.println("{}", borrowed);
            } else {
                console.println("{}", alias.value);
            }
        }
''')
        for flags in ((), ("--no-optimize",)):
            self.build(source, *flags)
            results = self.run_modes(0, "12 12\n42 42 42\n")
            self.assert_counts_agree(results)

            self.run_modes(139, "12 12\n42 42 42\n", "invalid reference handle", ("destroyed-cell",))
            self.run_modes(139, "12 12\n42 42 42\n", "invalid reference handle", ("borrow",))

    def test_retained_fixed_array_and_live_list(self):
        declarations = '''
const make = func -> ListPointer<int64> {
    let original: int64[] = [10, 20, 30, 40];
    let whole: ListPointer<int64> = new(original, 0, 4);
    let middle = whole.sub(start: 1, end: 3);
    middle.set(1, 31);
    console.println("{} {}", original[2], whole.value_at(2));
    return middle;
};
'''
        source = program('''
        let middle = make();
        let smallest = middle.sub(1, 2);
        console.println("{} {} {}", middle.len(), smallest.value_at(0), middle.is_empty());
        let list: List<int64> = new([1, 2, 3]);
        let view: ListPointer<int64> = new(list, 0, 3);
        let sub = view.sub(1, 3);
        list[1] = 22;
        sub.set(1, 33);
        console.println("{} {}", sub.value_at(0), list[2]);
        if (args.length != 0) {
            list.append(4);
            list.remove_at(3);
            console.println("{}", sub.len());
        }
''', declarations)
        expected = "31 31\n2 31 false\n22 33\n"
        for flags in ((), ("--no-optimize",)):
            self.build(source, *flags)
            self.assert_counts_agree(self.run_modes(0, expected))
            self.run_modes(139, expected, "index out of bounds: stale ListPointer view", ("change",))

    NIL_DECLARATIONS = """
.Immutable
let Fixed = class (
    export last n: int = 0;
);
let Mutable = class (
    export let n: int = 0;
);

const nil_unique = func(pointer: UniquePointer<Mutable>?) {
    let _ = (pointer as UniquePointer<Mutable>).with_read<int>(func(target: Mutable) -> int => target.n);
};
const nil_shared = func(pointer: SharedPointer<Fixed>?) {
    let _ = (pointer as SharedPointer<Fixed>).read();
};
const nil_weak = func(pointer: WeakPointer<Fixed>?) {
    let _ = (pointer as WeakPointer<Fixed>).is_alive();
};
const nil_soft = func(pointer: SoftPointer<Fixed>?) {
    let _ = (pointer as SoftPointer<Fixed>).is_available();
};
const nil_atomic = func(pointer: AtomicPointer<Fixed>?) {
    (pointer as AtomicPointer<Fixed>).load().release();
};
const nil_locked = func(pointer: LockedPointer<int64>?) {
    let _ = (pointer as LockedPointer<int64>).read();
};
const nil_text = func(kind: string) -> string {
    if (kind == "unique-text") {
        let pointer: UniquePointer<Mutable>? = nil;
        return (pointer as UniquePointer<Mutable>).to_string();
    } else if (kind == "shared-text") {
        let pointer: SharedPointer<Fixed>? = nil;
        return (pointer as SharedPointer<Fixed>).to_string();
    } else if (kind == "weak-text") {
        let pointer: WeakPointer<Fixed>? = nil;
        return (pointer as WeakPointer<Fixed>).to_string();
    } else if (kind == "soft-text") {
        let pointer: SoftPointer<Fixed>? = nil;
        return (pointer as SoftPointer<Fixed>).to_string();
    } else if (kind == "atomic-text") {
        let pointer: AtomicPointer<Fixed>? = nil;
        return (pointer as AtomicPointer<Fixed>).to_string();
    }
    let pointer: LockedPointer<int64>? = nil;
    return (pointer as LockedPointer<int64>).to_string();
};
"""

    def test_a_method_of_a_nil_pointer_traps(self):
        # Neura0.3.1.md 6.3, item 16 and 3.2, for the six types of 2.4 to 2.9:
        # a method call on nil is trap 139 in every tier, in both builds. A pointer type is never absent now, so the
        # call goes through `p as P` on a `P?` that is absent, which traps there.
        body = """
        let kind = args[0];
        if (kind == "unique") { nil_unique(nil); }
        else if (kind == "shared") { nil_shared(nil); }
        else if (kind == "weak") { nil_weak(nil); }
        else if (kind == "soft") { nil_soft(nil); }
        else if (kind == "atomic") { nil_atomic(nil); }
        else if (kind == "locked") { nil_locked(nil); }
        else { console.println("{}", nil_text(kind)); }
"""
        for flags in ((), ("--no-optimize",)):
            self.build(program(body, self.NIL_DECLARATIONS), *flags)
            for kind in ("unique", "shared", "weak", "soft", "atomic", "locked"):
                with self.subTest(flags=flags, kind=kind):
                    self.run_modes(139, "", "nil class reference", (kind,))
                with self.subTest(flags=flags, kind=kind, method="to_string"):
                    self.run_modes(139, "", "nil class reference", (kind + "-text",))

    def test_bounds_and_nil(self):
        self.build(program('''
        let original: int[] = [1, 2, 3];
        let view: ListPointer<int> = new(original, 0, 3);
        if (args[0] == "negative") {
            view.value_at(-1);
        } else if (args[0] == "range") {
            let rejected: ListPointer<int> = new(original, 2, 1);
        } else if (args[0] == "end") {
            view.sub(0, 4);
        } else if (args[0] == "max") {
            view.set(2147483647, 10);
        } else if (args[0] == "nil-cell") {
            let absent: cell.Cell<int>? = nil;
            let invalid: Pointer<int> = new(absent as cell.Cell<int>);
        } else {
            let absent: Pointer<int>? = nil;
            (absent as Pointer<int>).read();
        }
'''))
        for case in ("negative", "range", "end", "max"):
            self.run_modes(139, "", "source bounds failure (trap reason 2)", (case,))
        self.run_modes(139, "", "nil class reference", ("nil",))
        self.run_modes(139, "", "nil class reference", ("nil-cell",))

    def test_list_pointer_indices_at_the_extremes(self):
        # Neura0.3.1.md 6.3, item 4: an index of a view is an int32 (Numbers.md: int is int32), so its extremes are
        # -1, the int32 minimum and maximum, and exactly the length. Each traps with the same reason in every tier
        # and in both builds, through value_at and set, over an array, a subview and a list.
        source = program('''
        let original: int[] = [1, 2, 3, 4];
        let view: ListPointer<int> = new(original, 1, 4);
        let items: List<int> = new([1, 2, 3, 4]);
        let listed: ListPointer<int> = new(items, 1, 4);
        let inner = view.sub(1, 3);
        let index = 0;
        if (args[1] == "neg") { index = -1; }
        else if (args[1] == "min") { index = -2147483648; }
        else if (args[1] == "max") { index = 2147483647; }
        else if (args[1] == "len") { index = 3; }
        else if (args[1] == "ok") { index = 2; }
        if (args[0] == "get") { console.println("{}", view.value_at(index)); }
        else if (args[0] == "set") { view.set(index, 9); console.println("{}", view.value_at(index)); }
        else if (args[0] == "list-get") { console.println("{}", listed.value_at(index)); }
        else if (args[0] == "list-set") { listed.set(index, 9); console.println("{}", listed.value_at(index)); }
        else { console.println("{}", inner.value_at(index - 1)); }
''')
        for flags in ((), ("--no-optimize",)):
            self.build(source, *flags)
            for access in ("get", "set", "list-get", "list-set"):
                with self.subTest(flags=flags, access=access, index="ok"):
                    self.assert_counts_agree(self.run_modes(0, "4\n" if access.endswith("get") else "9\n", None, (access, "ok")))
                for index in ("neg", "min", "max", "len"):
                    with self.subTest(flags=flags, access=access, index=index):
                        self.assert_counts_agree(
                            self.run_modes(139, "", "source bounds failure (trap reason 2)", (access, index)))
            # A subview's own length is 2: index 2 of the inner view is one past its end, though still inside the
            # array it views.
            with self.subTest(flags=flags, access="sub", index="len"):
                self.run_modes(139, "", "source bounds failure (trap reason 2)", ("sub", "len"))
        # An int64 index is not an int32: it is rejected where it is written, so no wider value reaches the view.
        self.source.write_text(source.replace(
            "let index = 0;", "let index: int64 = 9223372036854775807;"), encoding="utf-8")
        checked = self.command("check", "--error-format=json", self.source)
        self.assertEqual(checked.returncode, 1, checked.stderr)
        self.assertEqual(json.loads(checked.stderr.splitlines()[0])["code"], "E0403", checked.stderr)

    def test_erasure_reflection_and_native_packing(self):
        declarations = "import Std.Reflect.Type.TypeDescriptor as types;\n" + FOREIGN + """
const invoke_erased = func<T>(value: T) {
    native().invoke(value);
};
"""
        source = program('''
        let ptr: Pointer<int64> = new(cell.of<int64>(19));
        let erased: class = ptr;
        let held: any = ptr;
        let values: List<any> = new([held]);
        console.println("{} {}", typeof(values[0]).name, types.of_value(erased).fields.length);
        if (args.length != 0) {
            if (args[0] == "class") {
                native().invoke(erased);
            } else if (args[0] == "generic-class") {
                invoke_erased<class>(erased);
            } else if (args[0] == "destroy") {
                destroy erased;
            } else {
                invoke_erased<any>(held);
            }
        }
''', declarations)
        self.build(source)
        self.run_modes(0, "Pointer<int64> 0\n")
        for erased in ("class", "generic-class", "any"):
            self.run_modes(134, "Pointer<int64> 0\n", "argument does not fit", (erased,))
        self.run_modes(134, "Pointer<int64> 0\n", "a managed pointer cannot be destroyed", ("destroy",))

    def test_c2_native_variadic_rejects_static_any(self):
        source = FOREIGN + """
const reject = func {
    let held: any = 5 as int64;
    native().invoke(held);
};
"""
        self.source.write_text(source, encoding="utf-8")
        checked = self.command("check", "--error-format=json", self.source)
        self.assertEqual(checked.returncode, 1, checked.stderr)
        diagnostic = json.loads(checked.stderr.splitlines()[0])
        self.assertEqual(diagnostic["code"], "E0493", checked.stderr)
        self.assertIn("operation is not defined for any", diagnostic["message"])
        primary = next(span for span in diagnostic["spans"] if span["primary"])
        self.assertEqual(source[primary["offset"]:primary["offset"] + primary["length"]], "held")

    def test_c4_generic_native_argument_uses_existing_nir_version(self):
        source = program("""
        invoke_generic<int64>(5);
""", FOREIGN + """
const invoke_generic = func<T>(value: T) {
    native().invoke(value);
};
""").removeprefix(POINTER)
        self.build(source)

        module = self.path / "native-generic.nir"
        emitted = self.command("emit-ir", self.source, "-o", module)
        self.assertEqual(emitted.returncode, 0, emitted.stderr)
        artifact = module.read_bytes()
        self.assertEqual(artifact[:6], b"NEIR\x01\x00")
        # The generic native argument adds no NeuraIR version: the module has the minor of the same program
        # that calls the handle directly, which the class types it names set (1.24 since non-null types).
        direct = self.path / "native-direct.nra"
        direct.write_text(source.replace("invoke_generic<int64>(5);", "native().invoke(5 as int64);"), encoding="utf-8")
        baseline = self.path / "native-direct.nir"
        emitted = self.command("emit-ir", direct, "-o", baseline)
        self.assertEqual(emitted.returncode, 0, emitted.stderr)
        self.assertEqual(int.from_bytes(artifact[6:8], "little"), int.from_bytes(baseline.read_bytes()[6:8], "little"))
        self.assertIn(b"$native_argument", artifact)

        rebuilt = self.path / "native-generic.nvr"
        built = self.command("build", module, "-o", rebuilt)
        self.assertEqual(built.returncode, 0, built.stderr)
        self.assertTrue(rebuilt.read_bytes() == self.image.read_bytes())

    def reject(self, text, code, message, use, notes=(), monitor_note=False):
        """Checks one rejection: its code, message, primary line, and notes."""
        self.source.write_text(text, encoding="utf-8")
        result = self.command("check", "--error-format=json", self.source)
        self.assertEqual(result.returncode, 1, result.stderr)
        diagnostic = next(json.loads(line) for line in result.stderr.splitlines()
                          if line.startswith("{") and json.loads(line)["severity"] == "error")
        self.assertEqual(diagnostic["code"], code, result.stderr)
        self.assertIn(message, diagnostic["message"])
        primary = next(span for span in diagnostic["spans"] if span["primary"])
        self.assertEqual(primary["line"], next(i for i, line in enumerate(text.splitlines(), 1) if use in line),
                         result.stderr)
        for note in notes:
            self.assertTrue(any(note in item for item in diagnostic["notes"]), result.stderr)
        if not monitor_note:
            self.assertFalse(any("monitor" in item for item in diagnostic["notes"]), result.stderr)
        return diagnostic

    KINDS_HEADER = POINTER + """import Std.Concurrent.Parallel as parallel;
.Immutable
let Fixed = class (
    export last n: int = 0;
);
let Mutable = class (
    export let n: int = 0;
);
"""
    # One shareable and one task-local instantiation of each declared kind.
    SHAREABLE = ("SharedPointer<Fixed>", "WeakPointer<Fixed>", "SoftPointer<Fixed>", "AtomicPointer<Fixed>",
                 "LockedPointer<Mutable>")
    TASK_LOCAL = ("UniquePointer<Mutable>", "SharedPointer<Mutable>", "WeakPointer<Mutable>", "SoftPointer<Mutable>")

    def accept(self, text):
        self.source.write_text(text, encoding="utf-8")
        result = self.command("check", "--error-format=json", self.source)
        self.assertEqual(result.returncode, 0, result.stderr)

    def test_declared_kinds_accept_their_targets(self):
        self.accept(self.KINDS_HEADER + """
const use = func(a: UniquePointer<Mutable>, b: SharedPointer<int[]>, c: WeakPointer<Mutable>, d: SoftPointer<List<int>>,
               e: AtomicPointer<Fixed>, f: LockedPointer<int>, g: LockedPointer<Mutable>) {};
""")
        for name, code, message, declaration in (
            ("unique value", "E0418", "UniquePointer needs a class or interface type", "UniquePointer<string>"),
            ("shared value", "E0418", "SharedPointer needs a managed object type", "SharedPointer<int>"),
            ("weak value", "E0418", "WeakPointer needs a managed object type", "WeakPointer<bool>"),
            ("soft tuple", "E0418", "SoftPointer needs a managed object type", "SoftPointer<(int, int)>"),
            ("atomic interface", "E0418", "AtomicPointer needs an .Immutable class type", "AtomicPointer<Shape>"),
            ("atomic mutable", "E0580", "an AtomicPointer can hold only a deeply immutable value",
             "AtomicPointer<Mutable>"),
        ):
            with self.subTest(target=name):
                self.reject(self.KINDS_HEADER + """
let Shape = interface (
    let area = func -> int;
);
const use = func(pointer: """ + declaration + """) {};
""", code, message, "const use = func(pointer:")

    def test_declared_kinds_follow_the_transfer_rules(self):
        for kind in self.SHAREABLE:
            with self.subTest(spawn=kind):
                self.accept(self.KINDS_HEADER + f"""
const read = func(pointer: {kind}) {{}};
const use = func(pointer: {kind}) {{
    scope {{ spawn read(pointer); }}
}};
""")
        for kind in self.TASK_LOCAL:
            with self.subTest(spawn=kind):
                diagnostic = self.reject(self.KINDS_HEADER + f"""
const read = func(pointer: {kind}) {{}};
const use = func(pointer: {kind}) {{
    scope {{ spawn read(pointer); }}
}};
""", "E0602", "given to a spawned task", "spawn read")
                self.assertTrue(diagnostic["notes"], diagnostic)
        for kind in self.SHAREABLE + self.TASK_LOCAL:
            with self.subTest(item=kind):
                # A UniquePointer is not a type argument (E0466), which is
                # found before any task rule.
                owner = kind.startswith("UniquePointer")
                self.reject(self.KINDS_HEADER + f"""
const read = func(pointer: {kind}) -> int => 1;
const use = func(pointers: {kind}[]) {{
    let _ = parallel.map<{kind}, int>(pointers, read, parallel.limits(1000, 1000));
}};
""", "E0466" if owner else "E0602", "a type argument" if owner else "given to a parallel item", "parallel.map")
            with self.subTest(worker_global=kind):
                self.reject(self.KINDS_HEADER + f"""
const shared: {kind}? = nil;
const read = func(n: int) -> int {{
    if (shared) {{
        return n;
    }}
    return 0;
}};
const use = func {{
    let _ = parallel.map<int, int>([1], read, parallel.limits(1000, 1000));
}};
""", "E0601", "uses the binding 'shared'", "parallel.map")
        # A const global read by a spawned call follows the task rule.
        self.accept(self.KINDS_HEADER + """
const shared: SharedPointer<Fixed>? = nil;
const read = func() -> bool => shared == nil;
const use = func {
    scope { spawn read(); }
};
""")
        self.reject(self.KINDS_HEADER + """
const shared: UniquePointer<Mutable>? = nil;
const read = func() -> bool => shared == nil;
const use = func {
    scope { spawn read(); }
};
""", "E0601", "uses the binding 'shared'", "spawn read")

    def test_declared_kinds_keep_the_pointer_boundaries(self):
        kinds = self.SHAREABLE + ("UniquePointer<Mutable>",)
        for kind in kinds:
            # Every kind has a constructor now.
            if not kind.startswith(("SharedPointer", "WeakPointer", "AtomicPointer", "LockedPointer", "SoftPointer",
                                    "UniquePointer")):
                with self.subTest(constructor=kind):
                    self.reject(self.KINDS_HEADER + f"""
const use = func {{
    let pointer: {kind} = new();
}};
""", "E0507", "constructor is not exported", "= new()")
            with self.subTest(destroy=kind):
                self.reject(self.KINDS_HEADER + f"""
const use = func(pointer: {kind}) {{
    destroy pointer;
}};
""", "E0514", "managed pointer cannot be destroyed", "destroy pointer")
            with self.subTest(native=kind):
                self.reject(self.KINDS_HEADER + FOREIGN + f"""
const use = func(pointer: {kind}) {{
    native().invoke(pointer);
}};
""", "E0403", "not a native value", "invoke(pointer)")
        self.reject(self.KINDS_HEADER + """
const use = func(pointer: SharedPointer<Fixed>) {
    let weak = pointer as WeakPointer<Fixed>;
};
""", "E0415", "cannot change a managed pointer", "as WeakPointer")

    SHARED_DECLARATIONS = """import Std.Core.Optional as optional;
import * from Std.Core.Result;
import * from Std.Core.Unit;

let Node = class (
    export let value: int64 = 0;
    export let parent: WeakPointer<Node>? = nil;
    export let init = func(initial: int64) {
        value = initial;
    };
);

const alive = func(weak: WeakPointer<Node>) -> string {
    match (weak.upgrade()) {
        optional.Optional.Some(strong) => {
            last value = strong.read().value;
            strong.release();
            return "alive " + value.to_string();
        },
        optional.Optional.None => {},
    }
    return "gone";
};

const scoped = func(owner: SharedPointer<Node>) -> Result<Unit> {
    using (const copy = owner.clone()) {
        console.println("scoped {}", copy.read().value);
    }
    return Result<Unit>.Ok(Unit.Value);
};
"""

    @both_builds
    def test_shared_and_weak_pointers(self):
        self.build(program("""
        let root: SharedPointer<Node> = new(new Node(1));
        let alias = root.clone();
        console.println("{} {} {}", root.read().value, alias.read().value, root.read() == alias.read());
        let weak = root.downgrade();
        root.with_mut(func(node: Node) {
            node.value = 5;
        });
        let doubled = alias.with_read<int64>(func(node: Node) -> int64 => node.value * 2);
        console.println("{} {} {}", doubled, alive(weak), weak.is_alive());
        scoped(alias);
        root.release();
        console.println("{}", alive(weak));
        alias.close();
        alias.close();
        console.println("{} {}", alive(weak), weak.is_alive());
        let data: int64[] = [10, 20, 30];
        let numbers: SharedPointer<int64[]> = new(data);
        let items: SharedPointer<List<int64>> = new(new([4, 5]));
        console.println("{} {}", numbers.read()[1], items.read().length);
        if (args.length != 0) {
            if (args[0] == "twice") {
                alias.release();
            } else if (args[0] == "released") {
                alias.read();
            } else if (args[0] == "borrowed") {
                let other: SharedPointer<Node> = new(new Node(2));
                other.with_mut(func(node: Node) {
                    other.with_read<int64>(func(inner: Node) -> int64 => inner.value);
                });
            } else {
                let other: SharedPointer<Node> = new(new Node(3));
                let target = other.read();
                destroy target;
            }
        }
""", self.SHARED_DECLARATIONS))
        expected = "1 1 true\n10 alive 5 true\nscoped 5\nalive 5\ngone false\n20 2\n"
        self.assert_counts_agree(self.run_modes(0, expected))
        self.run_modes(134, expected, "invalid state: SharedPointer released twice", ("twice",))
        self.run_modes(134, expected, "invalid state: released SharedPointer", ("released",))
        self.run_modes(134, expected, "invalid state: SharedPointer is borrowed by with_mut", ("borrowed",))
        self.run_modes(139, expected, "pointer-owned storage is released by collection", ("destroy",))

    @both_builds
    def test_shared_pointers_cross_tasks_with_immutable_targets(self):
        self.build(program("""
        let root: SharedPointer<Config> = new(new Config(7));
        let weak = root.downgrade();
        scope {
            last a = spawn use(root.clone(), 10);
            last b = spawn use(root.clone(), 10);
            last c = spawn probe(weak);
            console.println("{} {}", a.join() + b.join(), c.join());
        }
        console.println("{}", weak.is_alive());
        root.release();
        console.println("{}", weak.is_alive());
""", """import Std.Core.Optional as optional;

.Immutable
let Config = class (
    export last level: int;
    export let init = func(value: int) {
        level = value;
    };
);

const use = func(owner: SharedPointer<Config>, rounds: int) -> int {
    let total = 0;
    for (let i: int = 0; i < rounds; i++) {
        last copy = owner.clone();
        total += copy.read().level;
        copy.release();
    }
    owner.release();
    return total;
};

const probe = func(weak: WeakPointer<Config>) -> bool {
    match (weak.upgrade()) {
        optional.Optional.Some(strong) => {
            last seen = strong.read().level == 7;
            strong.release();
            return seen;
        },
        optional.Optional.None => {},
    }
    return false;
};
"""))
        for quantum in ("1", "1024"):
            self.assert_counts_agree(self.run_modes(0, "140 true\ntrue\nfalse\n", limits=("--task-quantum", quantum)))

    def test_shared_pointer_images_and_artifacts(self):
        self.build(program("""
        let owner: SharedPointer<Node> = new(new Node(4));
        console.print_line(owner.read().value.to_string());
""", self.SHARED_DECLARATIONS))
        image = self.image.read_bytes()
        self.assertEqual(image[:4], b"NEUR")
        # It needs NVR 1.12, which was never released on its own, so it is
        # written as 1.18 (docs/runtime/NVR.md, Released versions).
        self.assertEqual(int.from_bytes(image[6:8], "little"), 18)
        ir = self.path / "shared.nir"
        rebuilt = self.path / "rebuilt.nvr"
        assembly = self.path / "shared.nvra"
        assembled = self.path / "assembled.nvr"
        for arguments in (("emit-ir", self.source, "-o", ir), ("build", ir, "-o", rebuilt),
                          ("disassemble", self.image, "-o", assembly), ("assemble", assembly, "-o", assembled)):
            result = self.command(*arguments)
            self.assertEqual(result.returncode, 0, result.stderr)
        # The NeuraIR file holds the whole Pointer module, whose SoftPointer
        # registers a soft cell (1.19) and whose classes are never absent
        # (1.21), so it is written as 1.24; the image holds only what the program reaches, so it
        # needs only NVR 1.12.
        self.assertEqual(ir.read_bytes()[:8], b"NEIR\x01\x00\x18\x00")
        self.assertTrue(rebuilt.read_bytes() == image, "building from NeuraIR changed the image")
        self.assertTrue(assembled.read_bytes() == image, "assembling the disassembly changed the image")
        self.assertIn("retain-object-storage", assembly.read_text(encoding="utf-8"))
        older = bytearray(image)
        older[6] = 9
        (self.path / "older.nvr").write_bytes(bytes(older))
        result = self.command("run", "--runtime=off", "--gpu=off", self.path / "older.nvr")
        self.assertNotEqual(result.returncode, 0)
        self.assertIn("the image uses NVR 1.12 features but declares 1.9", result.stderr)

    def test_shared_pointer_targets_must_be_fresh(self):
        declarations = POINTER + """
let Node = class (
    export let value: int64 = 0;
);
const Registered = class (
    export const init = func {
        keep(instance);
    };
);
let kept: Registered? = nil;
const keep = func(item: Registered) {
    kept = item;
};
"""
        for body in (
            "const take = func -> SharedPointer<Node> => new(new Node());",
            "const take = func -> SharedPointer<Node> {\n    let node = new Node();\n    return new(node);\n};",
            "const take = func -> SharedPointer<int[]> {\n    let data: int[] = [1, 2];\n    return new(data);\n};",
            "const take = func -> SharedPointer<List<int>> => new(new([1, 2]));",
            # A range literal is a fresh list, whatever its bounds read: they are copied integers.
            "const take = func(n: int64) -> SharedPointer<List<int64>> => new(new(0 .. n));",
            "const take = func(source: SharedPointer<Node>) -> SharedPointer<List<int64>> =>\n"
            "    new(new(0 .. source.read().value));",
            "const take = func -> SharedPointer<List<int64>> {\n    let items: List<int64> = new(0 .. 3);\n"
            "    return new(items);\n};",
        ):
            with self.subTest(accepted=body):
                self.accept(declarations + body + "\n")
        for name, body, use, note in (
            ("parameter", "const take = func(node: Node) -> SharedPointer<Node> => new(node);", "new(node)", None),
            ("used twice", "const take = func -> SharedPointer<Node> {\n    let node = new Node();\n    node.value = 2;\n"
             "    return new(node);\n};", "return new(node)", "'node' is used again elsewhere"),
            ("captured", "const take = func -> SharedPointer<Node> {\n    let node = new Node();\n"
             "    let read = func() -> int64 => node.value;\n    return new(node);\n};", "return new(node)",
             "'node' is used again elsewhere"),
            ("constructor keeps it", "const take = func -> SharedPointer<Registered> => new(new Registered());",
             "new(new Registered())", "the constructor of 'Registered' keeps its receiver"),
            ("named range used twice", "const take = func -> SharedPointer<List<int64>> {\n"
             "    let items: List<int64> = new(0 .. 3);\n    items.append(9);\n    return new(items);\n};",
             "return new(items)", "'items' is used again elsewhere"),
            ("list parameter", "const take = func(items: List<int64>) -> SharedPointer<List<int64>> => new(items);",
             "new(items)", None),
        ):
            with self.subTest(rejected=name):
                diagnostic = self.reject(declarations + body + "\n", "E0465",
                                         "a SharedPointer takes ownership of a value that nothing else refers to", use)
                if note:
                    self.assertTrue(any(note in item for item in diagnostic["notes"]), diagnostic)

    def test_shared_pointer_specification_examples(self):
        source = (pathlib.Path(__file__).with_name("spec-shared.nra")).read_text(encoding="utf-8")
        self.build(source)
        self.run_modes(0, "1 1\n3\n1\n10\n")

    @both_builds
    def test_atomic_and_locked_pointers(self):
        self.build(pathlib.Path(__file__).with_name("spec-atomic-locked.nra").read_text(encoding="utf-8"))
        self.assert_counts_agree(self.run_modes(0, "false false true false\n2\ntrue false\n"))
        self.build(program("""
        let first: SharedPointer<Config> = new(new Config(false));
        let slot: AtomicPointer<Config> = new(first);
        let state = locked<Box>(func -> Box => new Box());
        state.update(func(box: Box) -> Box {
            box.count = 4;
            return box;
        });
        console.println("{} {}", state.with<int>(func(box: Box) -> int => box.count), state.to_string());
        if (args.length != 0) {
            if (args[0] == "released") {
                first.release();
                let other: SharedPointer<Config> = new(new Config(true));
                other.release();
                slot.store(other);
            } else {
                state.with<int>(new func(box: Box) -> int => state.with<int>(func(inner: Box) -> int => inner.count));
            }
        }
""", """
.Immutable
let Config = class (
    export last debug: bool;
    export let init = func(enabled: bool) {
        debug = enabled;
    };
);
let Box = class (
    export let count: int = 0;
);
"""))
        self.run_modes(0, "4 LockedPointer\n")
        self.run_modes(134, "4 LockedPointer\n", "invalid state: released SharedPointer", ("released",))
        self.run_modes(134, "4 LockedPointer\n", "invalid state: guard already held", ("reentry",))

    @both_builds
    def test_atomic_and_locked_pointers_cross_tasks(self):
        self.build(program("""
        let counter: LockedPointer<int64> = new(0);
        let first: SharedPointer<Version> = new(new Version(0));
        let slot: AtomicPointer<Version> = new(first);
        first.release();
        scope {
            spawn bump(counter, 10);
            spawn bump(counter, 10);
            spawn publish(slot, 100);
            spawn publish(slot, 200);
        }
        last final = slot.load();
        console.println("{} {}", counter.read(), final.read().number == 104 || final.read().number == 204);
""", """
.Immutable
let Version = class (
    export last number: int;
    export let init = func(value: int) {
        number = value;
    };
);

const bump = func(counter: LockedPointer<int64>, rounds: int) {
    for (let i: int = 0; i < rounds; i++) {
        counter.update(func(value: int64) -> int64 => value + 1);
    }
};

const publish = func(slot: AtomicPointer<Version>, first: int) {
    for (let i: int = 0; i < 5; i++) {
        last next: SharedPointer<Version> = new(new Version(first + i));
        slot.store(next);
        next.release();
    }
};
"""))
        for quantum in ("1", "1024"):
            self.assert_counts_agree(self.run_modes(0, "20 true\n", limits=("--task-quantum", quantum)))

    def test_locked_pointer_state_stays_under_the_lock(self):
        declarations = POINTER + """
let Box = class (
    export let count: int = 0;
);
"""
        self.accept(declarations + """
const use = func -> int {
    let counter: LockedPointer<int> = new(1);
    let state = locked<Box>(func -> Box => new Box());
    return counter.read() + state.with<int>(func(box: Box) -> int => box.count);
};
""")
        for name, body, code, message, use in (
            ("constructor", "const use = func {\n    let state: LockedPointer<Box> = new(new Box());\n};",
             "E0602", "cannot be given to a LockedPointer constructor", "= new(new Box())"),
            ("read", "const use = func {\n    let state = locked<Box>(func -> Box => new Box());\n"
             "    let box = state.read();\n};", "E0580", "a LockedPointer can read only a deeply immutable value",
             "state.read()"),
            ("result", "const use = func {\n    let state = locked<Box>(func -> Box => new Box());\n"
             "    let box = state.with<Box>(func(box: Box) -> Box => box);\n};", "E0602", "is not transferable",
             "state.with<Box>"),
        ):
            with self.subTest(rejected=name):
                self.reject(declarations + body + "\n", code, message, use, monitor_note=True)

    SOFT_DECLARATIONS = """import Std.Core.Optional as optional;

let Blob = class (
    export last values: List<int64>;
    export let init = func(size: int64) {
        values = new(0 .. size);
    };
);

// Made in a function of its own, so that no slot of main holds the target.
const make = func(size: int64) -> SharedPointer<Blob> {
    let made: SharedPointer<Blob> = new(new Blob(size));
    return made;
};

const fetched = func(cache: SoftPointer<Blob>) -> string {
    match (cache.fetch()) {
        optional.Optional.Some(strong) => {
            last length = strong.read().values.length;
            strong.release();
            return "hit " + length.to_string();
        },
        optional.Optional.None => {},
    }
    return "miss";
};

const upgraded = func(weak: WeakPointer<Blob>) -> string {
    match (weak.upgrade()) {
        optional.Optional.Some(strong) => {
            last length = strong.read().values.length;
            strong.release();
            return "alive " + length.to_string();
        },
        optional.Optional.None => {},
    }
    return "gone";
};

// Grows the reachable heap by one list of `size` cells at a time, keeping
// only the last one, `rounds` times.
const pressure = func(rounds: int, size: int64) -> int {
    let total = 0;
    for (let round: int = 0; round < rounds; round++) {
        let block: List<int64> = new(0 .. size);
        total += block.length;
    }
    return total;
};
"""

    def test_soft_pointer_keeps_the_target_until_cleared(self):
        source = program("""
        let strong = make(3);
        let cache: SoftPointer<Blob> = new(strong);
        let other: SoftPointer<Blob> = new(strong);
        let weak = strong.downgrade();
        console.println("{} {} {}", cache.is_available(), fetched(cache), cache.to_string());
        strong.release();
        console.println("{} {} {} {}", cache.is_available(), weak.is_alive(), fetched(cache), upgraded(weak));
        cache.clear();
        cache.clear();
        console.println("{} {} {} {}", cache.is_available(), fetched(cache), other.is_available(), fetched(other));
        other.clear();
        console.println("{} {} {}", other.is_available(), weak.is_alive(), upgraded(weak));
        if (args.length != 0) {
            let again: SoftPointer<Blob> = new(strong);
        }
""", self.SOFT_DECLARATIONS)
        expected = ("true hit 3 SoftPointer\ntrue true hit 3 alive 3\nfalse miss true hit 3\n"
                    "false false gone\n")
        for flags in ((), ("--no-optimize",)):
            self.build(source, *flags)
            self.assert_counts_agree(self.run_modes(0, expected))
            self.run_modes(134, expected, "invalid state: released SharedPointer", ("again",))

    def soft_limit(self, low, high, completes):
        """The smallest --max-heap-cells in [low, high] at which `completes`
        holds for a tier-0 run, by bisection; `completes` must be monotonic."""
        self.assertTrue(completes(high), f"the run does not complete at {high} cells")
        self.assertFalse(completes(low), f"the run completes at {low} cells")
        while high - low > 1:
            middle = (low + high) // 2
            if completes(middle):
                high = middle
            else:
                low = middle
        return high

    def run_tier0(self, limit, args=()):
        return self.command("run", "--runtime=off", "--gpu=off", "--deny-native", "--tier=0", "--jit=off",
                            "--max-heap-cells", limit, self.image, "--", *args,
                            env=dict(os.environ, NEURA_TIER3="off"))

    def test_soft_pointer_eviction_at_the_heap_limit(self):
        source = program("""
        let strong = make(1000);
        let cache: SoftPointer<Blob> = new(strong);
        let spare: SoftPointer<Blob> = new(strong);
        let weak = strong.downgrade();
        let minor = make(10);
        let little: SoftPointer<Blob> = new(minor);
        minor.release();
        let small: SoftPointer<Blob> = new(make(10));
        let kept = make(20);
        let held: SoftPointer<Blob> = new(kept);
        let again = make(30);
        let revive: SoftPointer<Blob> = new(again);
        again.release();
        let claim = revive.fetch();
        if (args[0] != "owned") {
            strong.release();
        }
        if (args[0] == "large") {
            console.println("{}", pressure(1, (args.length as int64 - 1) * 100 - 500));
        }
        console.println("{} {}", pressure(20, 1000), cache.is_available());
        console.println("{} {}", weak.is_alive(), upgraded(weak));
        spare.clear();
        console.println("{} {} {}", fetched(cache), fetched(little), fetched(small));
        kept.release();
        match (claim) {
            optional.Optional.Some(strong_claim) => {
                strong_claim.release();
            },
            optional.Optional.None => {},
        }
        console.println("{} {}", fetched(held), fetched(revive));
""", self.SOFT_DECLARATIONS)
        evicted = "20000 false\nfalse gone\nmiss miss hit 10\nhit 20 hit 30\n"
        for flags in ((), ("--no-optimize",)):
            with self.subTest(flags=flags):
                self.build(source, *flags)
                # The smallest heap in which the released run completes. The
                # pressure evicts the soft-only targets: the large one, whose
                # WeakPointer then reports it gone and whose other SoftPointer
                # clears the expired group, and the small one whose last
                # SharedPointer was released. It does not evict the target
                # whose only SharedPointer is unreachable but unreleased, the
                # target `kept` owns, or the one a fetched claim holds: both
                # still hit once their claims end after the pressure.
                limit = self.soft_limit(1000, 100000, lambda cells: self.run_tier0(
                    cells, ("released",)).returncode == 0)
                limits = ("--max-heap-cells", str(limit))
                self.assert_counts_agree(self.run_modes(0, evicted, args=("released",), limits=limits))
                # Strong owner claims take precedence: the same heap traps.
                self.run_modes(137, "", "heap limit exceeded", ("owned",), limits=limits)
                # With room, nothing is evicted.
                self.run_modes(0, "20000 true\ntrue alive 1000\nhit 1000 hit 10 hit 10\nhit 20 hit 30\n",
                               args=("owned",), limits=("--max-heap-cells", "100000"))
                # Eviction runs, and still cannot make room for a request
                # under the limit (one argument per 100 cells of it) that
                # fits only without the live heap.
                self.run_modes(137, "", "heap limit exceeded", ("large",) + ("x",) * (limit // 100), limits=limits)
                # One cell less traps in every tier too.
                self.run_modes(137, "", "heap limit exceeded", ("released",),
                               limits=("--max-heap-cells", str(limit - 1)))

    def test_soft_pointer_eviction_for_every_target_kind(self):
        # The runtime clears field 0 of every armed soft cell, which the
        # library makes the optional of a class box for every T, so a target
        # of each kind a SoftPointer takes (E0418 refuses the rest), a class,
        # an interface, a list and an array, is cleared alike: after the
        # eviction its SoftPointer gives None, nothing traps, and a target an
        # owner claim holds keeps its value (NVR.md, Soft pointer cells).
        source = program("""
        let trigger = make(1000);
        let cache: SoftPointer<Blob> = new(trigger);
        trigger.release();
        let strong_class = make(5);
        let strong_shape = make_shape(7);
        let strong_list = make_list(4);
        let strong_array = make_array(2);
        let soft_class: SoftPointer<Blob> = new(strong_class);
        let soft_shape: SoftPointer<Shape> = new(strong_shape);
        let soft_list: SoftPointer<List<int64>> = new(strong_list);
        let soft_array: SoftPointer<int64[]> = new(strong_array);
        strong_class.release();
        strong_shape.release();
        strong_list.release();
        strong_array.release();
        let owned_class = make(6);
        let owned_shape = make_shape(8);
        let owned_list = make_list(3);
        let owned_array = make_array(1);
        let held_class: SoftPointer<Blob> = new(owned_class);
        let held_shape: SoftPointer<Shape> = new(owned_shape);
        let held_list: SoftPointer<List<int64>> = new(owned_list);
        let held_array: SoftPointer<int64[]> = new(owned_array);
        console.println("{} {} {} {}", shown(soft_class, func(b: Blob) -> string => b.values.length.to_string()),
            shown(soft_shape, func(t: Shape) -> string => t.size().to_string()),
            shown(soft_list, func(l: List<int64>) -> string => l.length.to_string()),
            shown(soft_array, func(a: int64[]) -> string => a.length.to_string()));
        console.println("{} {}", pressure(20, 1000), cache.is_available());
        console.println("{} {} {} {}", shown(soft_class, func(b: Blob) -> string => b.values.length.to_string()),
            shown(soft_shape, func(t: Shape) -> string => t.size().to_string()),
            shown(soft_list, func(l: List<int64>) -> string => l.length.to_string()),
            shown(soft_array, func(a: int64[]) -> string => a.length.to_string()));
        console.println("{} {} {} {}", shown(held_class, func(b: Blob) -> string => b.values.length.to_string()),
            shown(held_shape, func(t: Shape) -> string => t.size().to_string()),
            shown(held_list, func(l: List<int64>) -> string => l.length.to_string()),
            shown(held_array, func(a: int64[]) -> string => a.length.to_string()));
        console.println("{} {} {} {}", owned_class.read().values.length, owned_shape.read().size(), owned_list.read().length,
            owned_array.read().length);
""", self.SOFT_DECLARATIONS + """
let Shape = interface (
    let size = func -> int64;
);

let Sized = class implements Shape (
    export last count: int64;
    export let init = func(n: int64) {
        count = n;
    };

    export let size = func -> int64 => count;
);

// Made in functions of their own, so that no slot of main holds the target.
const make_shape = func(n: int64) -> SharedPointer<Shape> {
    let shape: Shape = new Sized(n);
    let made: SharedPointer<Shape> = new(shape);
    return made;
};

const make_list = func(n: int64) -> SharedPointer<List<int64>> {
    let values: List<int64> = new(0 .. n);
    let made: SharedPointer<List<int64>> = new(values);
    return made;
};

const make_array = func(n: int64) -> SharedPointer<int64[]> {
    let values: int64[] = 0 .. n;
    let made: SharedPointer<int64[]> = new(values);
    return made;
};

const shown = func<T>(cache: SoftPointer<T>, show: func(T) -> string) -> string {
    match (cache.fetch()) {
        optional.Optional.Some(strong) => {
            last text = show(strong.read());
            strong.release();
            return "hit " + text;
        },
        optional.Optional.None => {},
    }
    return "miss";
};
""")
        before = "hit 5 hit 7 hit 4 hit 2\n"
        kept = "hit 6 hit 8 hit 3 hit 1\n6 8 3 1\n"
        for flags in ((), ("--no-optimize",)):
            with self.subTest(flags=flags):
                self.build(source, *flags)
                limit = self.soft_limit(1000, 100000, lambda cells: self.run_tier0(cells).returncode == 0)
                self.run_modes(0, before + "20000 false\nmiss miss miss miss\n" + kept,
                               limits=("--max-heap-cells", str(limit)))
                # With room, nothing is evicted.
                self.run_modes(0, before + "20000 true\n" + before + kept,
                               limits=("--max-heap-cells", "100000"))

    def test_soft_reads_around_an_evicting_allocation(self):
        # A hot loop reads is_available() on both sides of an allocation.
        # The live heap grows each round, so in the largest heap that still
        # evicts, the evicting allocation comes late, after the loop has
        # reached the faster tiers; every mode must see the change in the
        # same round, and must not reuse the read from before it.
        source = program("""
        let strong = make(1000);
        let cache: SoftPointer<Blob> = new(strong);
        strong.release();
        let kept: List<int64> = new;
        let changed = -1;
        for (let round: int = 0; round < 400; round++) {
            let before = cache.is_available();
            let block: List<int64> = new(0 .. 200);
            kept.append(block.length as int64);
            let after = cache.is_available();
            if (before != after) {
                changed = round;
            }
        }
        console.println("{} {} {}", changed, kept.length, cache.is_available());
""", self.SOFT_DECLARATIONS)
        for flags in ((), ("--no-optimize",)):
            with self.subTest(flags=flags):
                self.build(source, *flags)
                # The largest heap in which the run still evicts, found at
                # tier 0: the larger the heap, the later the evicting round.
                def evicts(cells):
                    result = self.run_tier0(cells)
                    return result.returncode != 0 or result.stdout.split()[-1] == "false"
                limit = self.soft_limit(500, 100000, lambda cells: not evicts(cells)) - 1
                runs = self.run_modes(0, None, limits=("--max-heap-cells", str(limit)))
                seen = {result.stdout for result in runs.values()}
                self.assertEqual(len(seen), 1, seen)
                changed, length, available = seen.pop().split()
                self.assertGreater(int(changed), 100)
                self.assertEqual((length, available), ("400", "false"))

    def test_soft_reads_around_an_evicting_object_allocation(self):
        # As the test above, but the allocation between the two reads is an object (`new Pad()`), chained by a field store, with no list append (which would
        # summarize as an allocation itself): the
        # optimizer's effect summary of an object allocation must still say that it may evict (effects.cpp, the
        # soft cell fields), so the second read is not replaced by the first.
        source = program("""
        let strong = make(1000);
        let cache: SoftPointer<Blob> = new(strong);
        strong.release();
        let head: Pad? = nil;
        let count = 0;
        let changed = -1;
        for (let round: int = 0; round < 400; round++) {
            let before = cache.is_available();
            let pad = new Pad();
            pad.next = head;
            head = pad;
            count += 1;
            let after = cache.is_available();
            if (before != after) {
                changed = round;
            }
        }
        console.println("{} {} {}", changed, count, cache.is_available());
""", self.SOFT_DECLARATIONS + """
let Pad = class (
    export let a: int64 = 0;
    export let b: int64 = 0;
    export let c: int64 = 0;
    export let next: Pad? = nil;
);
""")
        for flags in ((), ("--no-optimize",)):
            with self.subTest(flags=flags):
                self.build(source, *flags)

                def evicts(cells):
                    result = self.run_tier0(cells)
                    return result.returncode != 0 or result.stdout.split()[-1] == "false"
                limit = self.soft_limit(500, 100000, lambda cells: not evicts(cells)) - 1
                runs = self.run_modes(0, None, limits=("--max-heap-cells", str(limit)))
                seen = {result.stdout for result in runs.values()}
                self.assertEqual(len(seen), 1, seen)
                changed, length, available = seen.pop().split()
                self.assertGreater(int(changed), 100)
                self.assertEqual((length, available), ("400", "false"))

    def test_soft_pointer_results_may_differ_between_builds(self):
        # Neura0.3.1.md 2.7 and IrOptimization.md "Resources": an optimized
        # build reuses the second call of the pure `measure`, so it allocates
        # once; the unoptimized build allocates again under pressure and
        # evicts. Each build is exact in every tier.
        literal = ", ".join(["0"] * 1500)
        self.build(program("""
        let strong = make(1000);
        let cache: SoftPointer<Blob> = new(strong);
        strong.release();
        let first = measure(0);
        let text = "abcdefgh";
        for (let round: int = 0; round < 7; round++) {
            text = text + text;
        }
        let second = measure(0);
        console.println("{} {} {}", first + second, text == "", cache.is_available());
""", self.SOFT_DECLARATIONS + """
// Pure: it writes only the list it allocates.
const measure = func(size: int) -> int {
    let values: List<int64> = new([""" + literal + """]);
    return values.length + size;
};
"""))
        optimized = self.image.read_bytes()
        self.build(self.source.read_text(encoding="utf-8"), "--no-optimize")
        unoptimized = self.image.read_bytes()
        found = None
        for cells in range(2000, 12000, 100):
            outputs = []
            for image in (optimized, unoptimized):
                self.image.write_bytes(image)
                result = self.run_tier0(cells)
                outputs.append(result.stdout if result.returncode == 0 else None)
            if None not in outputs and outputs[0] != outputs[1]:
                found = cells
                break
        self.assertIsNotNone(found, "no heap limit separates the builds")
        limits = ("--max-heap-cells", str(found))
        self.image.write_bytes(optimized)
        self.assert_counts_agree(self.run_modes(0, "3000 false true\n", limits=limits))
        self.image.write_bytes(unoptimized)
        self.assert_counts_agree(self.run_modes(0, "3000 false false\n", limits=limits))

    def test_atomic_pointer_sequences_survive_collections(self):
        # Neura0.3.1.md 6.3, item 13, in every mode this script runs (the
        # backend test heap.atomic_pointer_sequences_survive_collections
        # counts the collections at tiers 0 to 2). Each of its 1000 rounds per
        # task allocates at least a new Version (3 cells: the entry and two
        # fields) and its payload text "version N" (at least 10 cells: the
        # entry and 9 bytes; NVM.md, heap cells), many times the smallest heap
        # the run completes in, so collections ran during the sequences.
        source = pathlib.Path(__file__).with_name("atomic-collections.nra").read_text(encoding="utf-8")
        for flags in ((), ("--no-optimize",)):
            self.build(source, *flags)
            for args, quantum in (((), "1024"), (("tasks",), "1"), (("tasks",), "1024")):
                with self.subTest(flags=flags, args=args, quantum=quantum):
                    def completes(cells):
                        result = self.command("run", "--runtime=off", "--gpu=off", "--deny-native", "--tier=0",
                                              "--jit=off", "--task-quantum", quantum, "--max-heap-cells", cells,
                                              self.image, "--", *args, env=dict(os.environ, NEURA_TIER3="off"))
                        return result.returncode == 0
                    limit = self.soft_limit(100, 1 << 20, completes)
                    rounds = 1000 * (4 if args else 1)
                    self.assertGreater(13 * rounds, 5 * limit)
                    limits = ("--task-quantum", quantum, "--max-heap-cells", str(limit))
                    first = self.run_modes(0, None, args=args, limits=limits)
                    outputs = {result.stdout for result in first.values()}
                    self.assertEqual(len(outputs), 1, outputs)
                    again = self.run_modes(0, outputs.pop(), args=args, limits=limits)
                    self.assert_counts_agree(again)
                    self.run_modes(137, "", "heap limit exceeded", args,
                                   limits=("--task-quantum", quantum, "--max-heap-cells", str(limit - 1)))

    def test_soft_pointers_cross_tasks_with_immutable_targets(self):
        self.build(program("""
        let strong: SharedPointer<Config> = new(new Config(7));
        let cache: SoftPointer<Config> = new(strong);
        strong.release();
        scope {
            last a = spawn probe(cache);
            last b = spawn probe(cache);
            console.println("{} {}", a.join(), b.join());
        }
        cache.clear();
        console.println("{}", cache.is_available());
""", """import Std.Core.Optional as optional;

.Immutable
let Config = class (
    export last level: int;
    export let init = func(value: int) {
        level = value;
    };
);

const probe = func(cache: SoftPointer<Config>) -> int {
    match (cache.fetch()) {
        optional.Optional.Some(strong) => {
            last level = strong.read().level;
            strong.release();
            return level;
        },
        optional.Optional.None => {},
    }
    return 0;
};
"""))
        for quantum in ("1", "1024"):
            self.assert_counts_agree(self.run_modes(0, "7 7\nfalse\n", limits=("--task-quantum", quantum)))
        self.reject(POINTER + """
let Box = class (
    export let count: int = 0;
);
const peek = func(cache: SoftPointer<Box>) -> bool => cache.is_available();
const use = func(cache: SoftPointer<Box>) -> bool {
    scope {
        last task = spawn peek(cache);
        return task.join();
    }
};
""", "E0602", "", "spawn peek(cache)",
                    notes=("a SoftPointer crosses tasks only when its target type is deeply immutable",))

    def test_soft_pointer_images_need_nvr_1_13(self):
        self.build(program("""
        let strong = make(2);
        let cache: SoftPointer<Blob> = new(strong);
        console.print_line(cache.is_available().to_string());
""", self.SOFT_DECLARATIONS))
        image = self.image.read_bytes()
        # It needs NVR 1.13 and is written as 1.18, the newest version.
        self.assertEqual(int.from_bytes(image[6:8], "little"), 18)
        assembly = self.path / "soft.nvra"
        assembled = self.path / "assembled.nvr"
        for arguments in (("disassemble", self.image, "-o", assembly), ("assemble", assembly, "-o", assembled)):
            result = self.command(*arguments)
            self.assertEqual(result.returncode, 0, result.stderr)
        self.assertIn("register-soft-cell", assembly.read_text(encoding="utf-8"))
        self.assertTrue(assembled.read_bytes() == image, "assembling the disassembly changed the image")
        older = bytearray(image)
        older[6] = 9
        (self.path / "older.nvr").write_bytes(bytes(older))
        result = self.command("run", "--runtime=off", "--gpu=off", self.path / "older.nvr")
        self.assertNotEqual(result.returncode, 0)
        self.assertIn("the image uses NVR 1.13 features but declares 1.9", result.stderr)

    UNIQUE_DECLARATIONS = """
let Point = class (
    export let x: int64 = 0;
    export let y: int64 = 0;

    export let init = func(px: int64, py: int64) {
        x = px;
        y = py;
    };
);

let Shape = interface (
    let area = func -> int64;
);

let Square = class implements Shape (
    export let side: int64 = 0;

    export let init = func(value: int64) {
        side = value;
    };

    export let area = func -> int64 => side * side;
);

let Holder = class (
    export let owner: UniquePointer<Point>;

    export let init = func(first: UniquePointer<Point>) {
        owner = first;
    };
);

const held = func(x: int64) -> Holder => new Holder(new UniquePointer<Point>(new Point(x, x)));

const x_of = func(owner: UniquePointer<Point>) -> int64 => owner.with_read<int64>(func(point: Point) -> int64 => point.x);

// Takes the owner it is given and returns it.
const shift = func(owner: UniquePointer<Point>, by: int64) -> UniquePointer<Point> {
    owner.with_mut(func(point: Point) {
        point.x = point.x + by;
    });
    return owner;
};
"""

    def test_unique_pointer_moves_its_owner(self):
        source = program("""
        let owner: UniquePointer<Point> = new(new Point(1, 2));
        owner.with_mut(func(point: Point) {
            point.x = 10;
        });
        let transferred = owner.move();
        console.println("{}", x_of(shift(transferred.move(), 5)));
        let current = shift(new UniquePointer<Point>(new Point(3, 4)), 1);
        for (let i: int = 0; i < 3; i++) {
            current = shift(current, 1);
        }
        let shape: UniquePointer<Shape> = new(new Square(3));
        console.println("{} {} {}", x_of(current), shape.with_read<int64>(func(s: Shape) -> int64 => s.area()),
                        shape.to_string());
        let holder = held(7);
        let taken = holder.owner.move();
        console.println("{}", x_of(taken));
        if (args.length != 0) {
            if (args[0] == "moved") {
                console.println("{}", x_of(holder.owner.move()));
            } else if (args[0] == "nested") {
                let again = held(1);
                again.owner.with_mut(func(point: Point) {
                    console.println("{}", again.owner.with_read<int64>(func(inner: Point) -> int64 => inner.y));
                });
            } else {
                let again = held(1);
                again.owner.with_read<int64>(func(point: Point) -> int64 {
                    let _ = again.owner.move();
                    return 0;
                });
            }
        }
""", self.UNIQUE_DECLARATIONS)
        expected = "15\n7 9 UniquePointer\n7\n"
        for flags in ((), ("--no-optimize",)):
            with self.subTest(flags=flags):
                self.build(source, *flags)
                self.assert_counts_agree(self.run_modes(0, expected))
                # Uses the compiler cannot follow, through fields, are checked
                # by the owner when they run.
                self.run_modes(134, expected, "invalid state: moved UniquePointer", ("moved",))
                self.run_modes(134, expected, "invalid state: UniquePointer already borrowed", ("nested",))
                # `destroy` of the lent target is E0462 at compile time
                # (tests/ui/ownership/borrow-destroyed.nra), so it no longer
                # reaches the storage trap here; SharedPointer's test keeps it.
                self.run_modes(134, expected, "invalid state: UniquePointer already borrowed", ("taken",))

    def test_reflection_hides_unique_pointers(self):
        # Std.Reflect does not list or set a field that holds a UniquePointer,
        # and has no constructor or method that takes or returns one, so it
        # cannot copy an owner where the ownership check cannot see. Before,
        # the reflection code generated for such a class read the owner field
        # as a value, which was E0461 in the library.
        self.build(program("""
        let holder = new Keeper();
        let view = variants.of(holder);
        console.println("{} {}", view.field_named("count").get<int64>(), view.invoke_named("size", new).get<int64>());
        if (args.length != 0) {
            if (args[0] == "field") {
                let _ = view.field_named("owner");
            } else {
                let _ = view.invoke_named("give", new);
            }
        }
""", """import Std.Reflect.Dynamic.Variant as variants;

let Point = class (
    export let x: int64 = 0;
);

let Keeper = class (
    export let count: int64 = 3;
    export let owner: UniquePointer<Point>? = nil;

    export let give = func -> UniquePointer<Point> {
        let made: UniquePointer<Point> = new(new Point());
        return made;
    };

    export let size = func -> int64 => count;
);
"""))
        self.run_modes(0, "3 3\n")
        self.run_modes(134, "3 3\n", "reflection: Keeper has no field owner", ("field",))
        self.run_modes(134, "3 3\n", "reflection: Keeper has no method give", ("method",))

    def test_unique_pointer_specification_example(self):
        self.build(pathlib.Path(__file__).with_name("spec-unique.nra").read_text(encoding="utf-8"))
        self.run_modes(0, "10\n")

    def test_const_pointer_stays_in_its_task(self):
        # A Pointer to the same storage can still change it, so a read view is
        # not shared with another task, whatever its value type.
        view_note = "a ConstPointer reads storage that a Pointer in its task can still change"
        declarations = POINTER + ENTRY + '''
import Std.Concurrent.Channel as channels;
import Std.Concurrent.Parallel as parallel;
const consume = func(view: ConstPointer<int64>) -> int64 => view.read();
'''
        cases = (
            ("spawn", "given to a spawned task", '''
const reject = func(view: ConstPointer<int64>) {
    scope { spawn consume(view); }
};
''', "spawn consume"),
            ("nil", "given to a spawned task", '''
const reject = func {
    let view: ConstPointer<int64>? = nil;
    scope { spawn consume(view as ConstPointer<int64>); }
};
''', "spawn consume"),
            ("channel", "a channel's element type", '''
const reject = func {
    let (out, incoming, closer) = channels.open<ConstPointer<int64>>(1);
};
''', "channels.open"),
            ("item", "given to a parallel item", '''
const reject = func(views: ConstPointer<int64>[]) {
    let _ = parallel.map<ConstPointer<int64>, int64>(views, consume, parallel.limits(1000, 1000));
};
''', "parallel.map"),
        )
        for name, message, body, use in cases:
            with self.subTest(path=name):
                diagnostic = self.reject(declarations + body, "E0602", message, use, (view_note,))
                self.assertTrue(any(span.get("label") == "'ConstPointer<int64>' is marked .NotThreadSafe here"
                                    for span in diagnostic["spans"]), diagnostic)
        # A read view in a const global is not task-safe for a spawned call.
        self.reject(declarations + '''
let writable: Pointer<int64> = new(cell.of<int64>(3));
const view: ConstPointer<int64> = writable.as_const();
const read_view = func() -> int64 => view.read();
const reject = func {
    scope { spawn read_view(); }
};
''', "E0601", "not task-safe", "spawn read_view")

    def test_const_pointer_cannot_be_sent(self):
        view_note = "a ConstPointer reads storage that a Pointer in its task can still change"
        declarations = POINTER + "import Std.Concurrent.Channel as channels;\n"
        # A sender that comes from elsewhere: the value sent is checked at the
        # send, as a plain send and as a select arm.
        self.reject(declarations + '''
const reject = func(view: ConstPointer<int64>, out: channels.Sender<ConstPointer<int64>>) {
    out.send(view);
};
''', "E0602", "sent on a channel", "out.send(view)", (view_note,))
        self.reject(declarations + '''
const reject = func(view: ConstPointer<int64>, out: channels.Sender<ConstPointer<int64>>) {
    select {
        out.send(view) => {},
    }
};
''', "E0602", "sent on a channel", "out.send(view) =>", (view_note,))

    def test_mutable_pointer_and_view_move_through_join(self):
        source = pathlib.Path(__file__).with_name("join-move.nra").read_text(encoding="utf-8")
        self.build(source)
        self.run_modes(0, "6 2\n9\n")

    def test_const_pointer_with_frozen_list_stays_in_its_task(self):
        declarations = '''
import Std.Collections.Frozen as frozen;
const consume = func(view: ConstPointer<frozen.FrozenList<int>>) {
    console.println("{}", view.read().get(0));
};
'''
        initialization = '''
        let items = frozen.of<int>(23);
        let storage = cell.of<frozen.FrozenList<int>>(items);
        let pointer: Pointer<frozen.FrozenList<int>> = new(storage);
        let readonly = pointer.as_const();
'''
        self.build(program(initialization + "        consume(readonly);\n", declarations))
        self.run_modes(0, "23\n")

        source = program(initialization + "        scope { spawn consume(readonly); }\n", declarations)
        self.source.write_text(source, encoding="utf-8")
        result = self.command("check", "--error-format=json", self.source)
        self.assertEqual(result.returncode, 1, result.stderr)
        diagnostic = json.loads(result.stderr.splitlines()[0])
        self.assertEqual(diagnostic["code"], "E0602", result.stderr)
        self.assertEqual(diagnostic["spans"][0]["line"],
                         next(i for i, line in enumerate(source.splitlines(), 1) if "spawn consume" in line))
        self.assertTrue(any("a ConstPointer reads storage" in note for note in diagnostic["notes"]), result.stderr)

    def test_artifact_roundtrip(self):
        declarations = '''
const read = func(view: ConstPointer<int>, items: ListPointer<int>) {
    console.println("{} {}", view.read(), items.value_at(1));
};
'''
        self.build(program('''
        let storage = cell.of<int>(3);
        let borrow: &int = &storage.value;
        borrow = 8;
        let pointer: Pointer<int> = new(storage);
        let readonly = pointer.as_const();
        destroy storage;
        let values: int[] = [13, 21];
        let items: ListPointer<int> = new(values, 0, 2);
        observe(readonly);
        read(readonly, items);
''', declarations + '''
const observe = func(view: ConstPointer<int>) {
    console.println("{}", view.read());
};
'''))
        ir = self.path / "main.nir"
        ir_image = self.path / "compiled.nvr"
        assembly = self.path / "main.nvra"
        assembled = self.path / "assembled.nvr"
        for arguments in (("emit-ir", self.source, "-o", ir),
                          ("build", ir, "-o", ir_image),
                          ("disassemble", self.image, "-o", assembly),
                          ("assemble", assembly, "-o", assembled)):
            result = self.command(*arguments)
            self.assertEqual(result.returncode, 0, result.stderr)
        expected = self.image.read_bytes()
        self.assertTrue(ir_image.read_bytes() == expected, "building from NeuraIR changed the image")
        self.assertTrue(assembled.read_bytes() == expected, "assembling the disassembly changed the image")
        self.image = assembled
        self.assert_counts_agree(self.run_modes(0, "8\n8 21\n"))

    def test_pointer_artifact_with_law_and_nil_metadata(self):
        self.build(program('''
        let storage = cell.of<int>(3);
        let view: Pointer<int>? = new(storage);
        if (view) {
            console.println("{}", view.read());
        }
''', '''
let Proofs = module (
    export let Reflexive = law (
        for value: bool;
        claim: { value == value : bool };
    );
        | proof: {==};
);
'''))
        ir = self.path / "mixed.nir"
        result = self.command("emit-ir", self.source, "-o", ir)
        self.assertEqual(result.returncode, 0, result.stderr)
        # The Pointer module's own SoftPointer registers a soft cell (NeuraIR
        # 1.19) and is a class, never absent (1.21), so a program that
        # imports it is written as 1.24, the newest version.
        self.assertEqual(ir.read_bytes()[:8], b"NEIR\x01\x00\x18\x00")
        # The listing still reads; nil-narrowing facts (NNIL) are retired with the nil analysis, so the
        # narrowed optional records none.
        listing = self.command("emit-ir", "--no-optimize", ir)
        self.assertEqual(listing.returncode, 0, listing.stderr)
        verdict = self.command("prove", ir)
        self.assertEqual(verdict.returncode, 0, verdict.stderr)
        self.assertIn("PROVEN   Proofs.Reflexive", verdict.stdout)
        artifact_image = self.path / "mixed.nvr"
        built = self.command("build", ir, "-o", artifact_image)
        self.assertEqual(built.returncode, 0, built.stderr)
        self.assertEqual(artifact_image.read_bytes(), self.image.read_bytes())

    def test_reference_and_string_targets(self):
        declarations = '''
let Box = class (
    export let count: int = 0;
);
'''
        self.build(program('''
        let first = new Box();
        let boxes: Pointer<Box> = new(cell.of<Box>(first));
        boxes.read().count = 5;
        let alias = boxes.clone();
        console.println("{} {}", first.count, alias.read() === first);
        alias.write(new Box());
        console.println("{} {}", boxes.read() === first, boxes.read().count);
        let words: Pointer<string> = new(cell.of<string>("tea"));
        let copy = words.read();
        words.write(copy + " and cake");
        console.println("{} | {} | {}", copy, words.read(), words.as_const().read());
''', declarations))
        self.assert_counts_agree(self.run_modes(0, "5 true\nfalse 0\ntea | tea and cake | tea and cake\n"))

    def test_empty_views_and_stale_access(self):
        self.build(program('''
        let list: List<int64> = new([1, 2, 3]);
        let empty: ListPointer<int64> = new(list, 3, 3);
        let whole: ListPointer<int64> = new(list, 0, 3);
        let none = whole.sub(1, 1);
        console.println("{} {} {} {}", empty.len(), empty.is_empty(), none.is_empty(), whole.is_empty());
        if (args.length != 0) {
            if (args[0] == "empty-read") {
                empty.value_at(0);
            } else {
                list.append(4);
                if (args[0] == "stale-read") {
                    whole.value_at(0);
                } else if (args[0] == "stale-set") {
                    whole.set(0, 9);
                } else {
                    whole.sub(0, 1);
                }
            }
        }
'''))
        expected = "0 true true false\n"
        self.assert_counts_agree(self.run_modes(0, expected))
        self.run_modes(139, expected, "source bounds failure (trap reason 2)", ("empty-read",))
        for case in ("stale-read", "stale-set", "stale-sub"):
            self.run_modes(139, expected, "index out of bounds: stale ListPointer view", (case,))

    def test_repeated_runs_are_identical(self):
        self.build(pathlib.Path(__file__).with_name("join-move.nra").read_text(encoding="utf-8"))
        runs = [self.run_modes(0, "6 2\n9\n") for _ in range(3)]
        for name in runs[0]:
            self.assertEqual(len({(run[name].stdout, run[name].stderr) for run in runs}), 1, name)

    def test_handle_consumption_ignores_collection(self):
        # Each retain of a Cell takes its own storage handle, so a collection
        # that sweeps an earlier pointer's storage cannot change the handle a
        # later allocation gets (the trap detail names it).
        self.build(program('''
        let storage = cell.of<int64>(1);
        let first = touch(storage);
        let total = churn(10);
        let second = touch(storage);
        let victim = cell.of<int64>(5);
        destroy victim;
        if (first + second + total < 0) {
            return program.ExitCode.Failure;
        }
        let unreachable = victim.value;
''', '''
const touch = func(storage: cell.Cell<int64>) -> int64 {
    let view: Pointer<int64> = new(storage);
    return view.read();
};

const churn = func(rounds: int) -> int64 {
    let total: int64 = 0;
    for (let i: int = 0; i < rounds; i++) {
        let junk = cell.of<int64>(i as int64);
        total += junk.value;
    }
    return total;
};
'''))
        details = set()
        for limit in ("40", "60", "100000"):
            for result in self.run_modes(139, "", "invalid reference handle", limits=("--max-heap-cells", limit)).values():
                details.add(re.search(r"handle \d+", result.stderr).group(0))
        self.assertEqual(len(details), 1, details)

    def test_const_pointer_check_names_the_instantiation(self):
        text = POINTER + '''
let Mutable = class (export let field: int = 0;);
const expose = func<T>(ptr: Pointer<T>) -> ConstPointer<T> => ptr.as_const();
const reject = func {
    let ptr: Pointer<Mutable> = new(cell.of<Mutable>(new Mutable()));
    expose<Mutable>(ptr);
};
'''
        self.source.write_text(text, encoding="utf-8")
        result = self.command("check", "--error-format=json", self.source)
        self.assertEqual(result.returncode, 1, result.stderr)
        diagnostic = json.loads(result.stderr.splitlines()[0])
        self.assertEqual(diagnostic["code"], "E0580", result.stderr)
        lines = text.splitlines()
        primary = next(span for span in diagnostic["spans"] if span["primary"])
        self.assertEqual(primary["line"], next(i for i, line in enumerate(lines, 1) if "ptr.as_const" in line))
        self.assertTrue(any(span.get("label") == "instantiated here" and
                            span["line"] == next(i for i, line in enumerate(lines, 1) if "expose<Mutable>" in line)
                            for span in diagnostic["spans"]), result.stderr)

    def test_pointer_images_need_nvr_1_11(self):
        # The writer requires 1.11 for retain-cell-storage itself and for the
        # stale-view trap (writer.cpp, required_minor_version), with no task
        # and no TRNS cell layout in the image, and writes such an image as
        # 1.18, the newest version, since 1.11 was never released. The
        # version tests print without console formatting, whose
        # StringBuilder unwraps an optional and so needs NVR 1.15.
        for name, body in (
            ("pointer", "        let ptr: Pointer<int64> = new(cell.of<int64>(1));\n"
                        "        console.print_line(ptr.as_const().read().to_string());\n"),
            ("list view", "        let list: List<int64> = new([1, 2]);\n"
                          "        let view: ListPointer<int64> = new(list, 0, 2);\n"
                          "        console.print_line(view.value_at(1).to_string());\n"),
        ):
            with self.subTest(image=name):
                self.build(program(body))
                header = self.image.read_bytes()[:8]
                self.assertEqual(header[:4], b"NEUR")
                self.assertEqual(int.from_bytes(header[4:6], "little"), 1)
                self.assertEqual(int.from_bytes(header[6:8], "little"), 18)
                older = self.path / "older.nvr"
                older.write_bytes(self.image.read_bytes()[:6] + (9).to_bytes(2, "little") + self.image.read_bytes()[8:])
                result = self.command("run", "--runtime=off", "--gpu=off", older)
                self.assertIn("the image uses NVR 1.11 features but declares 1.9", result.stderr)
        # The same program without a pointer keeps a version 0.3.0 released.
        self.build(program("        console.print_line(1.to_string());\n"))
        self.assertLessEqual(int.from_bytes(self.image.read_bytes()[6:8], "little"), 9)

    def test_static_rejections(self):
        cases = [
            ("E0451", "unknown allocation site", '''
const retain = func(incoming: int[]) -> ListPointer<int> {
    return new(incoming, 0, incoming.length);
};
''', "incoming, 0"),
            ("E0580", "deeply immutable", '''
let Mutable = class (export let field: int = 0;);
const reject = func {
    let ptr: Pointer<Mutable> = new(cell.of<Mutable>(new Mutable()));
    ptr.as_const();
};
''', "ptr.as_const"),
            ("E0514", "managed pointer cannot be destroyed", '''
const reject = func(ptr: Pointer<int>) {
    destroy ptr;
};
''', "ptr;"),
            ("E0403", "not a native value", FOREIGN + '''
const reject = func(ptr: Pointer<int>) {
    native().invoke(ptr);
};
''', "ptr);"),
            ("E0403", "not a native value", FOREIGN + '''
const invoke_generic = func<T>(value: T) {
    native().invoke(value);
};
const reject = func(ptr: Pointer<int>) {
    invoke_generic<Pointer<int>>(ptr);
};
''', "invoke(value)"),
            ("E0403", "not a native value", FOREIGN + '''
const invoke_generic = func<T: class>(value: T) {
    native().invoke(value);
};
const reject = func(ptr: Pointer<int>) {
    invoke_generic<Pointer<int>>(ptr);
};
''', "invoke(value)"),
            ("E0403", "not a native value", FOREIGN + '''
const reject = func(ptr: Pointer<int>) {
    segments.of_address(ptr);
};
''', "of_address(ptr)"),
            ("E0415", "cannot change a managed pointer", '''
const reject = func(ptr: ConstPointer<int>) {
    let bad = ptr as Pointer<int>;
};
''', "ptr as Pointer"),
            ("E0507", "constructor is not exported", '''
const reject = func {
    let bad: ConstPointer<int> = new(cell.of<int>(1));
};
''', "new(cell.of<int>"),
            ("E0602", "not transferable", '''
const read = func(ptr: Pointer<int>) { ptr.read(); };
const reject = func(ptr: Pointer<int>) {
    scope { spawn read(ptr); }
};
''', "spawn read"),
            ("E0602", "not transferable", '''
const read = func(ptr: ListPointer<int>) { ptr.len(); };
const reject = func(ptr: ListPointer<int>) {
    scope { spawn read(ptr); }
};
''', "spawn read"),
            ("E0305", "unknown or inaccessible member", '''
const reject = func(ptr: ConstPointer<int>) {
    ptr.write(1);
};
''', "ptr.write"),
            ("E0602", "not transferable", '''
const apply = func(step: func() -> int) -> int => step();
const reject = func(ptr: Pointer<int>) {
    let read = new func() -> int => ptr.read();
    scope { spawn apply(read); }
};
''', "spawn apply"),
            ("E0601", "not task-safe", '''
let shared: Pointer<int> = new(cell.of<int>(1));
const read = func() -> int => shared.read();
const reject = func {
    scope { spawn read(); }
};
''', "spawn read"),
            ("E0602", "not transferable", '''
import Std.Concurrent.Parallel as parallel;
const read = func(view: ConstPointer<int>) -> int => view.read();
const reject = func(views: ConstPointer<int>[]) {
    let _ = parallel.map<ConstPointer<int>, int>(views, read, parallel.limits(1000, 1000));
};
''', "parallel.map"),
            ("E0580", "deeply immutable", '''
let Mutable = class (export let field: int = 0;);
const reject = func {
    let ptr: Pointer<Mutable> = new(cell.of<Mutable>(new Mutable()));
    let make = ptr.as_const;
    make();
};
''', "ptr.as_const"),
        ]
        for code, message, body, use in cases:
            with self.subTest(code=code, use=use):
                text = POINTER + body
                self.source.write_text(text, encoding="utf-8")
                result = self.command("check", "--error-format=json", self.source)
                self.assertEqual(result.returncode, 1)
                diagnostic = json.loads(result.stderr.splitlines()[0])
                self.assertEqual(diagnostic["code"], code, result.stderr)
                self.assertIn(message, diagnostic["message"])
                line = next(i for i, value in enumerate(text.splitlines(), 1) if use in value)
                self.assertEqual(diagnostic["spans"][0]["line"], line, result.stderr)


def run_all():
    """Runs every test, four at a time, and reports them in their order. Returns whether all passed."""
    def run(test):
        stream = io.StringIO()
        return unittest.TextTestRunner(stream=stream, verbosity=2).run(test).wasSuccessful(), stream.getvalue()

    tests = list(unittest.defaultTestLoader.loadTestsFromTestCase(PointerTests))
    with concurrent.futures.ThreadPoolExecutor(4) as pool:
        results = list(pool.map(run, tests))
    for passed, report in results:
        print(report, file=sys.stderr)
    failed = [test.id() for test, (passed, _) in zip(tests, results) if not passed]
    print(f"{len(tests) - len(failed)} of {len(tests)} pointer tests passed", *failed, sep="\n  ", file=sys.stderr)
    return bool(tests) and not failed


if __name__ == "__main__":
    if len(sys.argv) > 1:
        unittest.main()
    sys.exit(0 if run_all() else 1)
