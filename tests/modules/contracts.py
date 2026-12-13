"""Provider obligations, opaque aliases across artifacts and isolated NVM sessions."""

import hashlib
from pathlib import Path
import subprocess
import sys
import tempfile


neura = Path(sys.argv[1]).resolve()
fixtures = Path(__file__).resolve().parents[2] / "examples/modules/injection"


def run(*arguments, reject=False):
    result = subprocess.run([neura, *arguments], text=True, cwd=root, capture_output=True, timeout=90)
    if result.returncode != int(reject):
        raise AssertionError(f"{arguments}: {result.returncode}\n{result.stdout}\n{result.stderr}")
    return result.stderr if reject else result.stdout


def run_pinned(*args):
    # These test fixtures are local inputs, including negative cases that
    # need to reach the archive and contract checks behind the trust gate.
    digest = hashlib.sha256((root / args[-1]).read_bytes()).hexdigest()
    return run("run", "--trust-module-sha256", digest, *args)


def source(name, text):
    (root / name).write_text(text, encoding="utf-8")


def reject(text, *messages):
    source("bad.nra", text)
    errors = run("check", "bad.nra", reject=True)
    for message in messages:
        if message not in errors:
            raise AssertionError(f"expected {message}\n{errors}")


with tempfile.TemporaryDirectory() as tmp:
    root = Path(tmp)
    contract = """let Contract = module (
    export const Item: type;
    export const Limit: int;
    export comptime Size: int;
    .Pure
    export let valid = func() -> bool;
    export let Valid = law (holds: valid(););
    export let read = func() -> int => Limit;
    export let indirect = func() -> int => read();
    export let ready = func() -> int => 4;
);
"""
    reject(contract + "const Missing = module:Contract ();", "E0434", "'Item'", "'Size'", "'Limit'",
           "'valid'", "'Valid'", "bad.nra:12:")
    reject(contract + "last n = Contract.indirect();", "E0434", "'Limit'", "bad.nra:12:10")
    reject(contract + "last n = Contract.valid();", "E0434", "'valid'")
    source("partial.nra", contract + "last n = Contract.ready();")
    run("check", "partial.nra")
    reject("const FileValue: int;", "E0404")
    reject("const Closed = module (export const Value: int;);", "E0404")
    # A comptime module value is an ordinary compile-time value (Comptime.md):
    # reading a run-time binding is E1500, not a module rule of its own.
    reject("let M = module (let value = 1; export comptime Size = value;);", "E1500", "run-time binding")
    reject('.RequiresCapability("unlisted") let Bad = module ();', "E0905")
    reject('.Injectable(id: "sample@1") let Sample = module ();'
           '.RequiresCapability("fs") const Extra = module:Sample ();', "E0905", "undeclared capability")
    reject("sealed const Closed = module ();", "E0907")
    source("base.nra", "sealed export let Base = module (); const Local = module:Base ();")
    run("emit-ir", "base.nra", "-o", "base.nir")
    reject('import "base.nir" as base; const Remote = module:base ();', "E0914", "sealed module")
    reject("let A = module (export const X = 1;); let B = module:A (export override const X = 2;);", "E0913")
    reject("let A = module (export let x = 1;); let B = module:A (export let x = 2;);", "E0502")
    reject("let A = module (export const X: int;); let B = module:A (export let X = 1;);", "E0502")
    # A requirement that no provider can see, and fulfilments that differ
    # from their requirements, are reported as fulfilments, not overrides.
    reject("let A = module (let helper = func(x: int) -> int; export let use = func(x: int) -> int => helper(x););",
           "E0434", "requirement 'helper' must be exported", "export let helper")
    reject("let A = module (export let get = func(x: int) -> int;); const B = module:A (const get = func(x: int) -> int => x;);",
           "E0502", "the fulfilment of 'get' must be exported")
    reject("let A = module (export let get = func(x: int) -> int;); const B = module:A (export const get = func(x: bool) -> int => 1;);",
           "E0502", "the fulfilment of 'get' does not match its requirement")
    reject("let A = module (.NoDiscard export let get = func(x: int) -> int;); const B = module:A (export const get = func(x: int) -> int => x;);",
           "E0502", "must be .NoDiscard")
    reject("let A = module (export let get = func(x: int) -> int;); const B = module:A (.ThreadSafe export const get = func(x: int) -> int => x;);",
           "E0502", "cannot be .ThreadSafe")
    old = """import Std.Program as program;
let Entry = module:program.Entry (
    export override let main = func(args: string[]) -> program.ExitCode => program.ExitCode.Ok;
);
let Base = module (export let get = func() -> int;);
let First = module:Base (export override let get = func() -> int => 1;);
const Second = module:First (export override const get = func() -> int => 2;);
"""
    source("old.nra", old)
    run("check", "--fix", "old.nra")
    assert (root / "old.nra").read_text() == old.replace("override let", "let")
    run("check", "old.nra")
    # Collect an entire migration in one pass, including files with more
    # fulfilments than the ordinary diagnostic limit.
    requirements = "".join(f"export let f{i} = func() -> int;\n" for i in range(2500))
    methods = "".join(f"export override const f{i} = func() -> int => {i};\n" for i in range(2500))
    batch = f"let API = module (\n{requirements});\nconst Impl = module:API (\n{methods});"
    source("batch.nra", batch)
    run("check", "--fix", "batch.nra")
    assert (root / "batch.nra").read_text() == batch.replace("override const", "const")

    tokens = """export let Tokens = module (
    .Opaque
    export const Token = uint32;
    export let make = func() -> Token => 8;
    export let read = func(token: Token) -> uint32 => token + 1;
);
"""
    source("tokens.nra", tokens)
    run("emit-ir", "tokens.nra", "-o", "tokens.nir")
    assert (root / "tokens.nir").read_bytes()[:8] == b"NEIR\x01\x00\x19\x00"
    imports = 'import "tokens.nir" as first;\n' + tokens.replace("Tokens", "Second")
    reject(imports + "last wrong = first.read(Second.make());", "E0403", "Tokens.Token", "Second.Token")
    reject(imports + "last raw: uint32 = first.make();", "E0403")
    reject(imports + "last same = first.make() == first.make();", "E0403")
    reject(imports + "last raw = first.make() as uint32;", "E0415")
    source("use.nra", imports + "last token: first.Token = first.make(); last back = first.read(token);")
    run("check", "use.nra")
    # Outside its module an opaque value is only copied, passed, returned
    # and stored, also when its module comes from a .nir file.
    reject(imports + "last text = first.make().to_string();", "E0403", "cannot be converted to text")
    reject(imports + 'last text = $"{first.make()}";', "E0403", "cannot be converted to text")
    reject(imports + "last hash = first.make().hash_code();", "E0403", "cannot be hashed")
    reject(imports + "last same = first.make().equals(first.make());", "E0403", "cannot be compared")
    reject(imports + "last boxed: any = first.make();", "E0403", "cannot be boxed in an 'any'")
    reject(imports + "last kind = typeof(first.make());", "E0403", "inspected with typeof")
    reject(imports + "const show = func<T>(x: T) -> string => x.to_string(); last text = show(first.make());",
           "E0403", "cannot be a type argument of 'show'")
    reject(imports + "import Std.Collections.Map as maps; last seen = maps.create<first.Token, int>();",
           "E0403", "cannot be a type argument of 'Map'")
    reject(imports + "const Pair = record (token: first.Token); last text = Pair(token: first.make()).to_string();",
           "E0403", "cannot be converted to text")
    reject(imports + "last items: List<first.Token> = new; last text = items.to_string();",
           "E0403", "cannot be converted to text")
    # Generated encodings read the representation, so they refuse an opaque
    # alias from a .nir file as they do one from source.
    reject(imports + "import Std.Encoding.Json as json; const Pair = record (token: first.Token); "
           "let J = derive json.Codec<Pair>;", "E0403", "cannot be encoded by Json.Codec")
    reject(imports + "import Std.Reflect.Dynamic.Variant as variants; "
           "const box = func(token: first.Token) -> variants.Variant => variants.of(token);",
           "E0403", "cannot be a type argument of 'of'")
    reject(imports + 'import * from Std.Core.Result; .Server("/api") export const Api = module ('
           '.[Endpoint("GET /token"), Public] export const token = func() -> Result<first.Token> => '
           "Result<first.Token>.Ok(first.make()););", "E0403", "cannot cross an endpoint's wire schema")
    # Generic code over a module parameter or a handle does not know whether
    # the provider made an associated type opaque.
    rule = """let Rule = module (export const Move: type; export let make = func() -> Move;);
const Classic = module:Rule (.Opaque export const Move = uint32; export const make = func() -> Move => 41;);
"""
    reject(rule + "const show = func<R: Rule>() -> string => R.make().to_string(); last text = show<Classic>();",
           "E0403", "associated type 'Rule.Move'")
    reject(rule + "const S = module<R: Rule> (export const show = func() -> string => R.make().to_string();); "
           "last text = S<Classic>.show();", "E0403", "associated type 'Rule.Move'")
    reject(rule + "const show = func(selected: module<Rule>) -> string { last rules = selected; "
           "return rules.make().to_string(); }; last text = show(Classic);", "E0403", "associated type 'Rule.Move'")
    source("store.nra", imports + """last items: List<first.Token> = new;
items.append(first.make());
last maybe: first.Token? = items[0];
last back = first.read(maybe ?? first.make());""")
    run("check", "store.nra")

    for name in ("counter.nra", "host.nra", "provider.nra"):
        source(name, (fixtures / name).read_text())
    run("build", "provider.nra", "-o", "counter.nmod")
    manifest = run("inspect", "counter.nmod")
    # The archive records source paths relative to its sources, so the same
    # sources in another directory give the same bytes.
    (root / "elsewhere/deeper").mkdir(parents=True)
    for name in ("counter.nra", "provider.nra"):
        (root / "elsewhere/deeper" / name).write_text((root / name).read_text())
    subprocess.run([neura, "build", "provider.nra", "-o", "moved.nmod"], cwd=root / "elsewhere/deeper",
                   check=True, capture_output=True, timeout=90)
    assert (root / "elsewhere/deeper/moved.nmod").read_bytes() == (root / "counter.nmod").read_bytes()
    for directory in (root, root.resolve(), Path.home()):
        assert str(directory).encode() not in (root / "counter.nmod").read_bytes(), directory
    assert "PROVEN   RunningTotal.Involution" in run("prove", "counter.nmod")
    assert "Recorded 1 certificate and 0 tested laws" in run("decompile", "counter.nmod")
    assert "counter@1" in manifest and "1 certificate" in manifest and "neura.module.add" in manifest
    reject('import Std.Modules as sessions; last fake = new sessions.Session(1);', 'E0911')
    run("build", "host.nra", "-o", "host.nvr")
    expected = "4\n3\nfalse\n"
    pin = hashlib.sha256((root / "counter.nmod").read_bytes()).hexdigest()
    denied = "Open failed with 14\n"
    assert run("run", "host.nvr", "--", "counter.nmod") == denied
    assert run("run", "--trust-module-sha256", "0" * 64, "host.nvr", "--", "counter.nmod") == denied
    assert run("run", "--trust-module-sha256", pin, "--deny-all", "--allow-fs", "host.nvr",
               "--", "counter.nmod") == denied
    assert run("run", "--trust-module-sha256", "0" * 64, "--trust-module-sha256", pin, "host.nvr",
               "--", "counter.nmod") == expected
    for invalid in (pin[:-1], "z" * 64, pin + "0"):
        assert "64 lowercase hexadecimal digits" in run("run", "--trust-module-sha256", invalid,
                                                       "host.nvr", reject=True)
    assert run_pinned("--record", "trace", "host.nvr", "--", "counter.nmod") == expected
    assert run_pinned("--replay", "trace", "host.nvr", "--", "counter.nmod") == expected
    archive = (root / "counter.nmod").read_bytes()
    # Replay uses the bytes captured at the original file read.
    (root / "counter.nmod").rename(root / "offline.nmod")
    assert run("run", "--trust-module-sha256", pin, "--replay", "trace", "host.nvr", "--", "counter.nmod") == expected
    # Replaying the proof must also check the embedded contract itself.
    digest = manifest.split("contract ")[1].splitlines()[0].encode()
    altered = bytearray(archive)
    position = altered.index(digest, altered.index(b"NEIR"))
    altered[position] = ord("a") if altered[position] != ord("a") else ord("b")
    altered[-32:] = hashlib.sha256(altered[:-32]).digest()
    (root / "forged-contract.nmod").write_bytes(altered)
    assert "contract digest" in run("prove", "forged-contract.nmod", reject=True)
    # The final evidence byte and the final image byte are both covered
    # by the archive checksum, and neither corrupt file runs any startup code.
    for offset in (archive.index(b"NEUR", archive.index(b"NEIR")) - 5, -33):
        damaged = bytearray(archive)
        damaged[offset] ^= 1
        (root / "corrupt.nmod").write_bytes(damaged)
        assert "digest mismatch" in run("inspect", "corrupt.nmod", reject=True)
        assert run_pinned("host.nvr", "--", "corrupt.nmod") == "Open failed with 4\n"
    # A recomputed checksum is not proof of the evidence-to-image link.
    forged = bytearray(archive)
    forged[forged.index(b"neura.module.add", archive.index(b"NEUR")) + len("neura.module.")] = ord("b")
    forged[-32:] = hashlib.sha256(forged[:-32]).digest()
    (root / "forged.nmod").write_bytes(forged)
    assert "does not match conversion" in run("prove", "forged.nmod", reject=True)
    # Replace the image with one built from a same-shape contract whose law
    # the image violates, keeping manifest and evidence. The digest is
    # recomputed. The original operator pin must no longer match, even
    # though the archive still passes the inspection checksum.
    (root / "evil").mkdir()
    (root / "evil/counter.nra").write_text((root / "counter.nra").read_text().replace(
        "invert(invert(value)) == value", "invert(invert(value)) == invert(invert(value))"))
    (root / "evil/provider.nra").write_text((root / "provider.nra").read_text().replace("=> !value;", "=> false;"))
    subprocess.run([neura, "build", "provider.nra", "-o", "evil.nmod"], cwd=root / "evil", check=True,
                   capture_output=True, timeout=90)

    def image_span(data):
        position = 8
        def blob():
            nonlocal position
            size = int.from_bytes(data[position:position + 4], "little")
            position += 4 + size
            return position - size, position
        for _ in range(3):
            blob()
        capabilities = int.from_bytes(data[position:position + 4], "little")
        position += 4
        for _ in range(capabilities):
            blob()
        position += 12
        blob()
        return blob()

    evil = (root / "evil/evil.nmod").read_bytes()
    start, end = image_span(archive)
    evil_start, evil_end = image_span(evil)
    swapped = bytearray(archive[:start - 4]) + (evil_end - evil_start).to_bytes(4, "little") + \
        evil[evil_start:evil_end] + archive[end:-32]
    swapped += hashlib.sha256(swapped).digest()
    (root / "swapped.nmod").write_bytes(swapped)
    assert "does not match conversion" in run("prove", "swapped.nmod", reject=True)
    described = run("inspect", "swapped.nmod")
    assert "not authentication" in described and "1 certificate and 0 tested laws, UNVERIFIED" in described, described
    assert "the host must not rely on its laws" in described, described
    source("negate.nra", (root / "host.nra").read_text().replace('"invert", new(["true"])', '"invert", new(["false"])'))
    run("build", "negate.nra", "-o", "negate.nvr")
    assert run_pinned("negate.nvr", "--", "offline.nmod") == "4\n3\ntrue\n"
    assert run("run", "--trust-module-sha256", pin, "negate.nvr", "--", "swapped.nmod") == denied
    original = (root / "provider.nra").read_text()
    for body in ('trap_with_message("isolated");', "while (true) { total += 1; }"):
        source("provider.nra", original.replace("total += delta;", body))
        run("build", "provider.nra", "-o", "failure.nmod")
        assert run_pinned("host.nvr", "--", "failure.nmod") == "Call failed with 5\nCall failed with 1\nCall failed with 1\n"
    source("provider.nra", original)
    base = (root / "counter.nra").read_text()
    run("emit-ir", "counter.nra", "-o", "base.nir")
    source("linked.nra", original.replace("import Counter;", 'import "base.nir" as Counter;'))
    run("build", "--no-optimize", "--no-source-map", "--no-lift-hints", "linked.nra", "-o", "linked.nmod")
    assert "PROVEN   RunningTotal.Involution" in run("prove", "linked.nmod")
    assert run_pinned("host.nvr", "--", "linked.nmod") == expected
    source("counter.nra", base.replace("export let Involution", ".Tested(cases: 4) export let Involution"))
    run("build", "provider.nra", "-o", "sampled.nmod")
    assert "0 certificates and 1 tested" in run("inspect", "sampled.nmod")
    assert "TESTED   RunningTotal.Involution" in run("prove", "sampled.nmod")
    # A new default preserves the required interface of a previously built
    # provider. Changing a law keeps the name but changes its contract.
    source("counter.nra", base.replace("export let add", "export let default_value = func() -> int => 0; export let add"))
    run("build", "host.nra", "-o", "compatible.nvr")
    assert run_pinned("compatible.nvr", "--", "offline.nmod") == expected
    # The current default binds to the already running old counter. The
    # second call must see the mutation made inside the first default.
    source("counter.nra", base.replace("export let add",
           "export let bump = func(value: int32) -> int32 => add(value + 2); export let add"))
    source("fallback.nra", (root / "host.nra").read_text().replace('"add", new(["4"])', '"bump", new(["4"])'))
    run("build", "fallback.nra", "-o", "fallback.nvr")
    assert run_pinned("fallback.nvr", "--", "offline.nmod") == "6\n5\nfalse\n"
    # No narrowing through the host's integer representation. An overflow
    # in the current default ends the session like a trap in a callback.
    source("counter.nra", base.replace("export let add", """
        export let twice = func(value: uint64) -> uint64 => value * 2;
        export let adjust = func(value: int8) -> int8 => value - 1;
        export let add"""))
    host_text = (root / "host.nra").read_text()
    source("wide.nra", host_text.replace('"add", new(["4"])', '"twice", new(["9223372036854775807"])')
           .replace('"add", new(["-1"])', '"adjust", new(["-127"])')
           .replace('"invert", new(["true"])', '"twice", new(["9223372036854775808"])'))
    run("build", "wide.nra", "-o", "wide.nvr")
    assert run_pinned("wide.nvr", "--", "offline.nmod") == "18446744073709551614\n-128\nCall failed with 5\n"
    # The default itself is optional, but its new capability changes the contract.
    source("counter.nra", base.replace("export let add", '.RequiresCapability("clock") '
           'export let default_value = func() -> int => 0; export let add'))
    run("build", "host.nra", "-o", "new-grant.nvr")
    assert run_pinned("new-grant.nvr", "--", "offline.nmod") == "Open failed with 4\n"
    source("counter.nra", base.replace("invert(invert(value))", "value"))
    run("build", "provider.nra", "-o", "other-law.nmod")
    assert run_pinned("host.nvr", "--", "other-law.nmod") == "Open failed with 4\n"
    source("counter.nra", base.replace("counter@1", "counter@2"))
    run("build", "provider.nra", "-o", "other.nmod")
    assert run_pinned("host.nvr", "--", "other.nmod") == "Open failed with 4\n"
    source("counter.nra", '.RequiresCapability("clock")\n' + base)
    run("build", "provider.nra", "-o", "clock.nmod")
    run("build", "host.nra", "-o", "clock.nvr")
    assert run_pinned("clock.nvr", "--", "clock.nmod") == "Open failed with 14\n"
    host = (root / "host.nra").read_text()
    source("granted.nra", host.replace("ContractDigest, new,", 'ContractDigest, new(["clock"]),'))
    run("build", "granted.nra", "-o", "granted.nvr")
    assert run_pinned("granted.nvr", "--", "clock.nmod") == expected
    source("counter.nra", base)
    source("provider.nra", original.replace("total += delta;", 'last data: List<int> = new; while (true) { data.append(delta); }'))
    source("low.nra", host.replace("1000, 10000", "100000, 64"))
    run("build", "provider.nra", "-o", "memory.nmod")
    run("build", "low.nra", "-o", "low.nvr")
    assert run_pinned("low.nvr", "--", "memory.nmod") == "Call failed with 5\nCall failed with 1\nCall failed with 1\n"
    # The runner checks actual imports in addition to the manifest grants.
    source("provider.nra", "import Std.Io.Console as console;\n" +
           original.replace("total += delta;", 'total += delta; console.print_line("adding");'))
    assert "undeclared module capability 'console'" in run("build", "provider.nra", "-o", "unsafe.nmod", reject=True)
    source("counter.nra", '.RequiresCapability("console")\n' + base)
    source("out.nra", host.replace("ContractDigest, new,", 'ContractDigest, new(["console"]),'))
    run("build", "out.nra", "-o", "out.nvr")
    run("build", "--no-optimize", "provider.nra", "-o", "out.nmod")
    assert run_pinned("out.nvr", "--", "out.nmod") == "adding\n4\nadding\n3\nfalse\n"

    # Compare host-supplied defaults with the same operations compiled into
    # the provider. The old archive predates all five methods.
    source("counter.nra", (root / "counter.nra").read_text().replace("export let add", """
        export let zero = func(x: int32) -> bool => x == -0;
        export let four = func(x: int32) -> bool => x == 04;
        export let choose = func(x: int32) -> int32 => match (add(x)) {
            4 => add(1),
            5 => add(2),
            _ => add(1000),
        };
        .MaxSteps(steps: 1)
        export let limited = func(x: int32) -> int32 => add(add(x));
        .MaxSteps(steps: 2)
        export let nested = func(x: int32) -> int32 => add(x);
        export let add"""))
    run("build", "--no-optimize", "provider.nra", "-o", "updated.nmod")
    console_host = (root / "out.nra").read_text()

    def compare_defaults(program, expected_output):
        source("compare.nra", program)
        run("build", "--no-optimize", "compare.nra", "-o", "compare.nvr")
        for provider in ("out.nmod", "updated.nmod"):
            output = run_pinned("compare.nvr", "--", provider)
            assert output == expected_output, (provider, output, expected_output)

    # Compare numbers by value. Only the subject and the selected arm may
    # call add, exactly once apiece, using the same counter.
    compare_defaults(console_host.replace('"add", new(["4"])', '"zero", new(["0"])')
                     .replace('"add", new(["-1"])', '"four", new(["4"])')
                     .replace('"invert", new(["true"])', '"choose", new(["4"])'),
                     "true\ntrue\nadding\nadding\n5\n")
    compare_defaults(console_host.replace('"add", new(["4"])', '"choose", new(["5"])')
                     .replace('"add", new(["-1"])', '"choose", new(["-1"])'),
                     "adding\nadding\n7\nadding\nadding\n1006\nfalse\n")
    # One step covers only entry. Two allow the callback to begin, but its
    # state access must exhaust the budget before it can print "adding".
    # Both failures close the session before the remaining calls.
    for operation in ("limited", "nested"):
        compare_defaults(console_host.replace('"add", new(["4"])', f'"{operation}", new(["4"])'),
                         "Call failed with 5\nCall failed with 1\nCall failed with 1\n")

    # A host may tighten an existing default's budget. An older callback
    # must observe that limit both directly and through a new wrapper.
    source("counter.nra", (root / "counter.nra").read_text().replace("export let choose", """
        export let wrapper = func(x: int32) -> int32 => choose(x);
        .MaxSteps(steps: 1)
        export let choose"""))
    for operation in ("choose", "wrapper"):
        compare_defaults(console_host.replace('"add", new(["4"])', f'"{operation}", new(["4"])'),
                         "Call failed with 5\nCall failed with 1\nCall failed with 1\n")

    # The table example in ModuleInterfaces uses a fieldless enum as a
    # callback argument. The wire representation is its integer discriminant.
    source("lamp.nra", """.Injectable(id: "lamp@1")
export let Lamp = module (
    export const Light = enum (Red, Yellow, Green);
    export const Labels: table<Light, string>;
    export const label = func(light: Light) -> string => Labels[light];
);
""")
    source("english.nra", """import Lamp;
import { Light } from Lamp;
const English = module:Lamp (
    export const Labels = table (Light.Red => "stop", Light.Yellow => "wait", Light.Green => "go");
);
""")
    source("lights.nra", host.replace("Counter", "Lamp")
           .replace('"add", new(["4"])', '"label", new(["0"])')
           .replace('"add", new(["-1"])', '"label", new(["1"])')
           .replace('"invert", new(["true"])', '"label", new(["2"])'))
    run("build", "english.nra", "-o", "lamp.nmod")
    run("build", "lights.nra", "-o", "lights.nvr")
    assert run_pinned("lights.nvr", "--", "lamp.nmod") == "stop\nwait\ngo\n"
