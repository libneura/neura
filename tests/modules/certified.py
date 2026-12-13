"""Certified handles, independent image checks and host-supplied defaults."""

import hashlib
from pathlib import Path
import shutil
import subprocess
import sys
import tempfile


neura = Path(sys.argv[1]).resolve()
fixtures = Path(__file__).resolve().parents[2] / "examples/modules/certified"


def run(*args, reject=False):
    result = subprocess.run([neura, *args], cwd=root, capture_output=True, text=True, timeout=90)
    assert result.returncode == int(reject), (args, result.stdout, result.stderr)
    return result.stderr if reject else result.stdout


def run_pinned(*args):
    # These test fixtures are local inputs, including negative cases that
    # need to reach the archive and contract checks behind the trust gate.
    digest = hashlib.sha256((root / args[-1]).read_bytes()).hexdigest()
    return run("run", "--trust-module-sha256", digest, *args)


def rewrite(name, original, old, new):
    # Deliberately give a changed archive a valid checksum. Verification
    # must reach the actual claim and circuit, not a stale digest.
    assert old in original and len(old) == len(new)
    changed = original[:-32].replace(old, new, 1)
    (root / name).write_bytes(changed + hashlib.sha256(changed).digest())


with tempfile.TemporaryDirectory() as tmp:
    root = Path(tmp)
    for path in fixtures.glob("*.nra"):
        shutil.copy(path, root)
    base = (root / "toggle.nra").read_text()
    provider = (root / "provider.nra").read_text()
    host = (root / "host.nra").read_text()
    run("build", "--verdict", "provider.nra", "-o", "good.nmod")
    good = (root / "good.nmod").read_bytes()
    assert "Independently verified 1" in run("prove", "--verdict", "good.nmod")
    info = run("inspect", "good.nmod")
    assert "Finite certificate present, UNVERIFIED" in info and "invert at most 1 step" in info, info
    recovered = run("decompile", "good.nmod")
    assert "Finite certificate present, UNVERIFIED" in recovered and "Static step bound 1." in recovered
    digest = info.split("contract ")[1].splitlines()[0].encode()
    run("emit-ir", "host.nra", "-o", "host.nir")
    run("build", "host.nir", "-o", "host.nvr")
    assert run("run", "host.nvr", "--", "good.nmod") == "Rejected 14\n"
    for mode in ("--record", "--replay"):
        assert run_pinned(mode, "trace", "host.nvr", "--", "good.nmod") == "false true\n"

    # Recover the original NMOD 1 layout without the optional tables.
    prefix = bytearray(good[:good.index(b'{"evidence":') - 4])
    offset = 8
    for _ in range(3):
        offset += 4 + int.from_bytes(prefix[offset:offset + 4], "little")
    assert prefix[offset:offset + 4] == bytes(4) and prefix[offset + 4] & 16
    prefix[offset + 4] &= ~16
    (root / "legacy.nmod").write_bytes(prefix + hashlib.sha256(prefix).digest())
    assert "PROVEN" in run("prove", "legacy.nmod")
    assert run_pinned("host.nvr", "--", "legacy.nmod") == "Rejected 4\n"

    rewrite("table.nmod", good, b'"invert":[1,0]', b'"invert":[0,1]')
    rewrite("missing.nmod", good, b'neura.module.invert', b'neura.module.absent')
    rewrite("identity.nmod", good, b"toggle@1", b"toggle@2")
    marker = good.index(b"NEIR") + 8
    evidence = good[:marker] + bytes([good[marker] ^ 1]) + good[marker + 1:-32]
    (root / "evidence.nmod").write_bytes(evidence + hashlib.sha256(evidence).digest())
    assert run_pinned("host.nvr", "--", "evidence.nmod") == "Rejected 4\n"
    for name in ("table.nmod", "missing.nmod", "identity.nmod"):
        assert run_pinned("host.nvr", "--", name) == "Rejected 4\n"
        assert "does not match conversion" in run("prove", name, reject=True)

    # This *matching* image and table satisfy the provider's weaker law.
    # Even a substituted manifest must not change the host's proposition.
    (root / "toggle.nra").write_text(base.replace("invert(invert(input))", "input"))
    (root / "provider.nra").write_text(provider.replace("!input", "true"))
    run("build", "provider.nra", "-o", "weak.nmod")
    weak = (root / "weak.nmod").read_bytes()
    weak_digest = run("inspect", "weak.nmod").split("contract ")[1].splitlines()[0].encode()
    assert weak_digest != digest and b'"invert":[1,1]' in weak
    rewrite("forged.nmod", weak, weak_digest, digest)
    assert run_pinned("host.nvr", "--", "forged.nmod") == "Rejected 4\n"

    # Acyclic calls pay for the callee and the continuation regardless
    # of whether a runtime .MaxSteps budget was declared.
    (root / "toggle.nra").write_text(base)
    (root / "provider.nra").write_text(provider.replace(
        "export const invert", "const flip = func(x: bool) -> bool => !x;\n    .Pure\n    export const invert"
    ).replace("!input", "flip(input)"))
    run("build", "--no-optimize", "provider.nra", "-o", "calls.nmod")
    assert "invert at most 3 steps" in run("inspect", "calls.nmod")
    assert run_pinned("host.nvr", "--", "calls.nmod") == "false true\n"

    # A law over a function under .MaxSteps is not proved: the checker
    # establishes no bound on its steps, so each call may trap (Laws.md).
    (root / "toggle.nra").write_text(base.replace(".Pure", ".Pure\n    .MaxSteps(steps: 1)"))
    refused = run("build", "--no-optimize", "provider.nra", "-o", "budget.nmod", reject=True)
    assert "E1411" in refused and ".MaxSteps" in refused, refused
    # A per-call limit covers nested work even when the host allows more.
    (root / "toggle.nra").write_text(base.replace(
        "    export let Involution",
        "    .Pure\n    .MaxSteps(steps: 1)\n    export let twice = func(input: bool) -> bool;\n"
        "    export let Involution"))
    (root / "provider.nra").write_text(provider.replace(
        "    .Pure\n    export const invert",
        "    .Pure\n    export const twice = func(input: bool) -> bool => invert(invert(input));\n"
        "    .Pure\n    export const invert"))
    run("build", "--no-optimize", "provider.nra", "-o", "budget.nmod")
    (root / "provider.nra").write_text(provider)
    assert "cannot establish declared .MaxSteps" in run("inspect", "budget.nmod")
    assert "E1419" in run("prove", "--verdict", "budget.nmod", reject=True)
    run("build", "host.nra", "-o", "budget.nvr")
    assert run_pinned("budget.nvr", "--", "budget.nmod") == "Rejected 4\n"
    (root / "toggle.nra").write_text(base)

    # A checker must establish a bound before it runs even the entry.
    (root / "provider.nra").write_text(provider.replace(
        "module:Toggle (", "module:Toggle (\n    static scope { while (true) {} }"))
    run("build", "--no-optimize", "provider.nra", "-o", "cycle.nmod")
    assert "No static step bound: cyclic" in run("inspect", "cycle.nmod")
    assert "E1419" in run("prove", "--verdict", "cycle.nmod", reject=True)
    assert run_pinned("host.nvr", "--", "cycle.nmod") == "Rejected 4\n"

    # The new host uses an inherited operation absent from the old image.
    (root / "toggle.nra").write_text(base.replace(
        "    export let Involution",
        "    .Pure\n    export let again = func(x: bool) -> bool => invert(invert(x));\n"
        "    export let Involution"))
    (root / "host.nra").write_text(host.replace("bytes, 100", "bytes, 1").replace(
        "handle.invert(false)", "handle.again(false)"))
    run("build", "--no-optimize", "host.nra", "-o", "new.nvr")
    assert run_pinned("new.nvr", "--", "calls.nmod") == "Rejected 4\n"
    assert run_pinned("new.nvr", "--", "good.nmod") == "false false\n"

    # A portable default and a freshly compiled callback must agree. Use the
    # same host for both, including the two sides of the exact step boundary.
    (root / "provider.nra").write_text(provider)
    (root / "host.nra").write_text(host.replace("handle.invert(", "handle.again("))

    def compare_default(declarations, expected):
        (root / "toggle.nra").write_text(base.replace(
            "    export let Involution", declarations + "\n    export let Involution"))
        run("build", "--no-optimize", "host.nra", "-o", "current.nvr")
        run("build", "--no-optimize", "provider.nra", "-o", "rebuilt.nmod")
        for archive in ("good.nmod", "rebuilt.nmod"):
            actual = run_pinned("current.nvr", "--", archive)
            assert actual == expected, (declarations, archive, actual)
        if expected == "Rejected 4\n":
            assert "E1419" in run("prove", "--verdict", "rebuilt.nmod", reject=True)
        else:
            assert "Independently verified 1" in run("prove", "--verdict", "rebuilt.nmod")

    compare_default(".Pure export let again = func(x: bool) -> bool => (if (x) 4 else 0) == -0;", "false true\n")
    compare_default(""".Pure export let again = func(x: bool) -> bool => match (x) {
        false => true, true => false,
    };""", "false true\n")
    compare_default(""".Pure export let again = func(x: bool) -> bool => match (x) {
        false if x => false, true => match (x) { false => true, _ => false, }, _ => true,
    };""", "false true\n")
    compare_default(""".Pure .MaxSteps(steps: 1)
    export let again = func(x: bool) -> bool => invert(invert(x));""", "Rejected 4\n")
    # 'a' sorts before 'again'. Materializing it first must not let the
    # outer method count its table lookup instead of the full nested call.
    for steps, expected in ((4, "Rejected 4\n"), (5, "false true\n")):
        compare_default(f""".Pure export let a = func(x: bool) -> bool => invert(x);
        .Pure .MaxSteps(steps: {steps}) export let again = func(x: bool) -> bool => a(x);""", expected)

    # Cartesian input order, fieldless enum results and a nullary method.
    (root / "light.nra").write_text("""\
export let Light = module (export const Color = enum (Red, Yellow, Green););
""")
    (root / "toggle.nra").write_text("""\
import Light;
.Injectable(id: "toggle@1")
export let Toggle = module (
    .Pure
    export let flip = func(light: Light.Color, change: bool) -> Light.Color;
    .Pure
    export let initial = func() -> Light.Color;

    export let Involution = law (
        for light: Light.Color;
        for change: bool;
        claim: { flip(flip(light, change), change) == light : Light.Color };
    );
);
""")
    (root / "provider.nra").write_text("""\
import Toggle;
import Light;

const Inverter = module:Toggle (
    .Pure
    export const flip = func(light: Light.Color, change: bool) -> Light.Color => if (change) match (light) {
        Light.Color.Red => Light.Color.Green,
        Light.Color.Green => Light.Color.Red,
        Light.Color.Yellow => Light.Color.Yellow,
    } else light;
    .Pure
    export const initial = func() -> Light.Color => Light.Color.Red;
);
""")
    (root / "host.nra").write_text("import Light;\n" + host.replace(
        "handle.invert(true), handle.invert(false)",
        "handle.flip(handle.initial(), true) == Light.Color.Green, "
        "handle.flip(Light.Color.Yellow, false) == Light.Color.Yellow"))
    run("build", "--verdict", "provider.nra", "-o", "colors.nmod")
    run("build", "host.nra", "-o", "colors.nvr")
    assert run_pinned("colors.nvr", "--", "colors.nmod") == "true true\n"
