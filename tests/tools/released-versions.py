#!/usr/bin/env python3
"""Only released versions of the NeuraIR and NVR formats are read and written.

0.3.0 released NeuraIR 1.0 to 1.15 and NVR 1.0 to 1.9; the final versions of
0.3.1 are NeuraIR 1.24 and NVR 1.18. The versions in between changed while
0.3.1 was developed and were never released (docs/NirFormat.md and
docs/runtime/NVR.md, Released versions). A writer emits the earliest version
that encodes a file when that is a released one and otherwise the newest, and
every reader refuses an unreleased version at the header.

The test writes real artifacts, marks copies of them with each unreleased
version and checks the refusal at every command that reads them: for a .nir
file `emit-ir`, `build`, `prove` and an artifact import in `check`; for an
image `run` at each tier and at tier 2 with the JIT where the platform has
one, `disassemble`, `decompile`, `inspect-image`, and, where they are built, `build --native`
and `neura-server-host`. Released artifacts, including the
0.3.0 fixtures of the repository, are still read. The examples are written
with a released version.

Usage: released-versions.py <neura> <repository> [--native] [<neura-server-host>]
"""

from pathlib import Path
import subprocess
import sys
import tempfile

NEURA = Path(sys.argv[1]).resolve()
ROOT = Path(sys.argv[2]).resolve()
OPTIONAL = sys.argv[3:]
NATIVE = '--native' in OPTIONAL
HOSTS = [argument for argument in OPTIONAL if argument != '--native']
SERVER_HOST = Path(HOSTS[0]).resolve() if HOSTS else None

NIR_RELEASED = set(range(0, 16)) | {24, 25}
NVR_RELEASED = set(range(0, 10)) | {18, 19, 21}
NIR_UNRELEASED = range(16, 24)
NVR_UNRELEASED = range(10, 18)
NIR_REFUSAL = 'NeuraIR format 1.{} was written by a development build of Neura 0.3.1 and is not supported; ' \
              'rebuild the artifact from source'
NVR_REFUSAL = 'format version 1.{} was written by a development build of Neura 0.3.1 and is not supported; ' \
              'rebuild the image from source'

SHAPES = """export let Shapes = module (
    export const Point = record (x: int, y: int);
    export let total = func(p: Point) -> int => p.x + p.y;
);
"""

APP = """import "shapes.nir".Shapes as shapes;
import Std.Io.Console as console;
import Std.Program as program;

let Main = module:program.Entry (
    export let main = func(args: string[]) -> program.ExitCode {
        console.print_line(shapes.total(shapes.Point(2, 3)).to_string());
        return program.ExitCode.Ok;
    };
);
"""

HELLO = """import Std.Io.Console as console;
import Std.Program as program;

let Main = module:program.Entry (
    export let main = func(args: string[]) -> program.ExitCode {
        console.print_line("hello");
        return program.ExitCode.Ok;
    };
);
"""

failures = []


def run(command, cwd, timeout=120):
    return subprocess.run(command, cwd=cwd, capture_output=True, text=True, timeout=timeout)


def minor(path):
    return int.from_bytes(path.read_bytes()[6:8], 'little')


def stamped(source, target, version):
    data = bytearray(source.read_bytes())
    data[6:8] = version.to_bytes(2, 'little')
    target.write_bytes(data)
    return target


def refused(what, result, message):
    if result.returncode == 0 or message not in result.stdout + result.stderr:
        failures.append(f'{what}: expected the refusal "{message}", got status {result.returncode}\n'
                        f'{result.stdout}{result.stderr}')


def accepted(what, result, expected=None):
    if result.returncode != 0 or (expected is not None and expected not in result.stdout):
        failures.append(f'{what}: expected success, got status {result.returncode}\n{result.stdout}{result.stderr}')


def image_entries(image):
    entries = [(f'run --tier={tier}', [str(NEURA), 'run', f'--tier={tier}', str(image)]) for tier in (0, 1, 2)]
    entries.append(('run --jit=auto', [str(NEURA), 'run', '--tier=2', '--jit=auto', str(image)]))
    entries.append(('disassemble', [str(NEURA), 'disassemble', str(image), '-o', str(image.with_suffix('.nvra'))]))
    entries.append(('decompile', [str(NEURA), 'decompile', str(image)]))
    entries.append(('inspect-image', [str(NEURA), 'inspect-image', '--json', str(image)]))
    if NATIVE:
        entries.append(('build --native', [str(NEURA), 'build', '--native', str(image), '-o',
                                           str(image.with_suffix('.exe'))]))
    return entries


with tempfile.TemporaryDirectory() as scratch:
    scratch = Path(scratch)
    (scratch / 'shapes.nra').write_text(SHAPES, encoding='utf-8')
    (scratch / 'app.nra').write_text(APP, encoding='utf-8')
    (scratch / 'hello.nra').write_text(HELLO, encoding='utf-8')
    (scratch / 'bounded.nra').write_text(HELLO.replace('    export let main', '    .MaxSteps(steps: 100)\n    export let main'),
                                        encoding='utf-8')
    for command in (['emit-ir', 'shapes.nra', '-o', 'shapes.nir'], ['build', 'app.nra', '-o', 'app.nvr'],
                    ['emit-ir', 'bounded.nra', '-o', 'bounded.nir'], ['build', 'bounded.nir', '-o', 'bounded.nvr'],
                    ['build', 'hello.nra', '-o', 'hello.nvr']):
        result = run([str(NEURA), *command], scratch)
        if result.returncode != 0:
            sys.exit(f'neura {" ".join(command)} failed\n{result.stderr}')
    shapes = scratch / 'shapes.nir'
    written = shapes.read_bytes()
    app = scratch / 'app.nvr'
    hello = scratch / 'hello.nvr'
    bounded = scratch / 'bounded.nvr'
    if minor(scratch / 'bounded.nir') != 25:
        failures.append('bounded.nir: a function with a step limit needs NeuraIR 1.25')
    if minor(bounded) != 19:
        failures.append(f'bounded.nvr: written as NVR 1.{minor(bounded)}, expected 1.19')
    # A record needs NeuraIR 1.23 and the image of a program that links one
    # NVR 1.17: both are written at the first supported version that holds them.
    if minor(shapes) != 24:
        failures.append(f'shapes.nir: written as NeuraIR 1.{minor(shapes)}, expected 1.24')
    if minor(app) != 18:
        failures.append(f'app.nvr: written as NVR 1.{minor(app)}, expected 1.18')
    if minor(hello) not in NVR_RELEASED or minor(hello) > 9:
        failures.append(f'hello.nvr: written as NVR 1.{minor(hello)}, expected a version 0.3.0 released')

    # Each unreleased NeuraIR version, at each command that reads a .nir file.
    for version in NIR_UNRELEASED:
        message = NIR_REFUSAL.format(version)
        stamped(Path(scratch / 'shapes.nir'), shapes, version)
        for name, command in (('emit-ir', ['emit-ir', 'shapes.nir']),
                              ('build', ['build', 'shapes.nir', '-o', 'shapes.nvr']),
                              ('prove', ['prove', 'shapes.nir']),
                              ('check of an import', ['check', 'app.nra'])):
            result = run([str(NEURA), *command], scratch)
            refused(f'NeuraIR 1.{version}: {name}', result, message)
            if name == 'check of an import' and 'E0706' not in result.stdout + result.stderr:
                failures.append(f'NeuraIR 1.{version}: the import was not refused as E0706\n{result.stderr}')
    shapes.write_bytes(written)
    for name, command in (('emit-ir', ['emit-ir', 'shapes.nir']), ('check of an import', ['check', 'app.nra'])):
        accepted(f'NeuraIR 1.24: {name}', run([str(NEURA), *command], scratch))

    # Each unreleased NVR version, at each command that reads an image.
    for version in NVR_UNRELEASED:
        image = stamped(app, scratch / f'dev{version}.nvr', version)
        message = NVR_REFUSAL.format(version)
        for name, command in image_entries(image):
            refused(f'NVR 1.{version}: {name}', run(command, scratch), message)
        if SERVER_HOST is not None:
            result = run([str(SERVER_HOST), '--listen', '127.0.0.1:0', str(image)], scratch, timeout=60)
            refused(f'NVR 1.{version}: neura-server-host', result, message)
    for image, output in ((app, '5'), (hello, 'hello'), (bounded, 'hello')):
        for name, command in image_entries(image):
            accepted(f'NVR 1.{minor(image)}: {name}', run(command, scratch), output if name.startswith('run') else None)

    # The fixtures written by 0.3.0: NeuraIR files of 1.3 and 1.11 and images of
    # NVR 1.9 still read as before.
    legacy = ROOT / 'tests' / 'imports' / 'legacy-classes'
    for fixture in sorted(legacy.glob('*.nir')) + [ROOT / 'tests' / 'backend' / 'nir-versions' / 'hooks030.nir']:
        if minor(fixture) not in NIR_RELEASED or minor(fixture) > 15:
            failures.append(f'{fixture.name}: NeuraIR 1.{minor(fixture)} is not a version 0.3.0 released')
    for fixture in sorted(legacy.glob('*.nir')):
        accepted(f'{fixture.name}: emit-ir', run([str(NEURA), 'emit-ir', str(fixture)], scratch))
    for image in sorted((ROOT / 'tests' / 'fuzz' / 'corpus').glob('*.nvr')):
        if minor(image) not in NVR_RELEASED:
            failures.append(f'{image.name}: NVR 1.{minor(image)} is not a released version')
        result = run([str(NEURA), 'disassemble', str(image), '-o', str(scratch / 'corpus.nvra')], scratch)
        accepted(f'{image.name}: disassemble', result)

    # Only examples/comptime/comptime.nra and examples/apps/typed-routes.nra need
    # the additional NeuraIR revisions.
    # All examples retain released NVR versions, or 1.21 when they join an
    # integer into a string themselves (docs/runtime/NVR.md, Version 1.21).
    examples = sorted((ROOT / 'examples').rglob('*.nra'))
    written_examples = 0
    for source in examples:
        image = scratch / 'example.nvr'
        result = run([str(NEURA), 'build', str(source), '-o', str(image)], source.parent)
        if result.returncode != 0:
            continue
        written_examples += 1
        if minor(image) not in NVR_RELEASED:
            failures.append(f'{source.name}: written as NVR 1.{minor(image)}')
        listing = scratch / 'example.nir'
        result = run([str(NEURA), 'emit-ir', str(source), '-o', str(listing)], source.parent)
        # The compile-time example uses fixed arrays and comptime attributes,
        # which only NeuraIR 1.26 encodes (docs/NirFormat.md, Revision 1.26),
        # and the typed-routes application has a .Route table, whose generated
        # route functions only NeuraIR 1.27 encodes (Revision 1.27).
        expected = {'examples/comptime/comptime.nra': {26}, 'examples/apps/typed-routes.nra': {27}}.get(
            source.relative_to(ROOT).as_posix(), NIR_RELEASED)
        if result.returncode == 0 and minor(listing) not in expected:
            failures.append(f'{source.name}: written as NeuraIR 1.{minor(listing)}')
    if written_examples < 10:
        failures.append(f'only {written_examples} of {len(examples)} examples were built')

for failure in failures:
    print(failure)
print(f'{len(failures)} failures')
sys.exit(1 if failures else 0)
