#!/usr/bin/env python3
"""Runs the programs of the lifetime milestone (docs/design/Lifetime030.md)
in every build and execution mode.

Each `<name>.nra` in the directory, with its standard output in
`<name>.expected`, is built four ways: from source, unoptimized, from a
`.nir` module, and without names and a source map. Each image runs at tier
0, tier 1 and tier 2 (native code off and on), and with blocks lifted and
regions formed at their first execution (NEURA_TIER_EAGER=1) with tier 3
off, interpreted and native, with programs formed without tier 3
(NEURA_TIER_PROGRAMS=1), with every run checked against a shadow run at
tier 1 (NEURA_TIER_CHECK=2), with native tier 3 checked by its verifier
(NEURA_TIER3_VERIFY=1), and with native code off (NEURA_JIT=off).
These modes take --gc=auto. One mode for each of tiers 0 to 3 runs again
without a --gc option, which is the serial collector.

Every image round-trips through disassemble and assemble byte for byte,
and decompiles with and without provenance. A program with a generator
shows its state layout as inferred generator state when it decompiles with
names, and not without them or from the build without names. Every run of one image must
print the expected output and give the same
exit status, trap text, steps and peak heap cells, and the builds from
source, from `.nir` and without names give the same steps and peak heap
cells as each other. A program that traps
gives its status in `<name>.status`; its output is what it printed before
the trap. A program with `<name>.deopt` must form native tier 3 programs
and deoptimize out of one in each mode that file lists, one per line, so
that the deoptimization tests do not pass vacuously (the unoptimized build
is exempt: its calls are not inlined). A program with `<name>.deopt-in`
must deoptimize, in those modes, with the innermost frame in a function
whose provenance name ends with the text in that file, such as `.$resume`.

A program may list modes in `<name>.skip`, one per line after a line that
says why; the reason is printed.

With NEURA_TEST_SANITIZERS=1 (Tier 2's sanitizer job) the images are not
decompiled, except for a program with `<name>.deopt-in`, whose check needs
the provenance names: seven of the programs take about 20 s to decompile in a
Release build, which with eight decompiles each does not fit the job's six
hours when sanitized. The decompiler runs under the sanitizers in the
decompiler-* entries, and this check runs in full everywhere else.

Then each program's `.nir` is checked for the lifetime instructions and
generator attributes introduced in NeuraIR 1.14. A `<name>.plain` fixture
must contain none. The minor can be higher when it includes expression
operations or nil metadata from the program or its library imports. The
reader must reject a file marked as older than the features it contains.

Every fixture links a library class, so it is written as NeuraIR 1.21 and
its minor no longer shows the lowest version its operations need. With
--minimum, the directory holds modules that name no class, interface or `any`
(tests/lifetime/minimum): each is written as exactly the minor its first line
gives (`// minor: N`), holds lifetime operations exactly when that minor is
1.14, and a copy marked one minor older is refused with the text its second
line gives (`// older: TEXT`). So the writer still emits the earliest version
that can encode the file.

Usage: programs.py <neura> <directory> [fixture]
       programs.py <neura> <directory> --minimum

Omit the fixture stem to run all programs in the directory.
"""
import argparse
import os
import pathlib
import re
import subprocess
import sys
import tempfile

parser = argparse.ArgumentParser(description='Check the lifetime program fixtures.')
parser.add_argument('neura', type=pathlib.Path)
parser.add_argument('directory', type=pathlib.Path)
parser.add_argument('fixture', nargs='?', help='run one fixture by its filename stem')
parser.add_argument('--minimum', action='store_true',
                    help='check the minor version of the class-free modules in the directory')
args = parser.parse_args()
NEURA = args.neura.resolve()
DIRECTORY = args.directory.resolve()
LIFETIME_MINOR = 14
# NeuraIR 1.15 (nir_expressions_minor) holds concat text, the string chains
# that the standard library uses for its messages since the 0.3.0
# modernization (Std.Core.Error.message and others): a program that links one
# is written as 1.15 whatever else it uses.
EXPRESSIONS_MINOR = 15
# NeuraIR 1.21 (nir_non_null_minor): a file that names a class, interface or
# `any` type needs 1.21 and is written as 1.24, the newest minor; 1.16 to 1.23
# were never released (docs/NirFormat.md, Released versions). Every fixture
# links a library class, so its minor no longer tells which operations it
# uses; the listing does. A reader of a file before 1.21 reads as its optional
# only the class, interface and `any` types that the file's own sources
# declare in a value place, and rebuilds the embedded library files from the
# installed library (docs/NirFormat.md, Revision 1.21). So a copy marked 1.15,
# the last minor 0.3.0 released, gives one of the fixture's own value places
# an optional layer exactly when they name such a type, and keeps their types
# when they name none; such a copy reads as the same listing unless the
# fixture declares a class, which links it again. A fixture that also holds an
# operation of 1.16 to 1.20 cannot be such a copy, and the copy is refused for
# that operation.
NON_NULL_MINOR = 21
RELEASED_MINOR = 15
WRITTEN_NON_NULL_MINOR = 24
NON_NULL_ERROR = 'NeuraIR before 1.21'
EXPRESSIONS = re.compile(r'^[ \t]+(?:concat_text|type_of)\b', re.MULTILINE)
LIFETIME = re.compile(r'^[ \t]+(?:cleanup|pending|yield)\b| @generator\.resume\(', re.MULTILINE)
# What a reader of 1.15 says of a construct of 1.16 to 1.20 in such a copy.
LATER_OPERATION = re.compile(r'requires? NeuraIR format 1\.(1[6-9]|20)\b')
GENERATOR_STATE = 'inferred from provenance names, not from the circuit: generator state; resume index'
YIELD = re.compile(r'^\s*yield\b', re.MULTILINE)

BASE = {'NEURA_GPU': 'off', 'PATH': '/usr/bin:/bin'}
if os.name == 'nt':
    BASE.update({name: os.environ[name] for name in ('PATH', 'SystemRoot') if name in os.environ})
TIMEOUT = 300 * int(os.environ.get('NEURA_TEST_TIMEOUT_SCALE', '1'))
SANITIZERS = os.environ.get('NEURA_TEST_SANITIZERS') == '1'
# (name, environment, run options)
AUTOMATIC = [
    ('tier0', {}, ['--tier=0']),
    ('tier1', {}, ['--tier=1']),
    ('tier2-jit-off', {'NEURA_TIER3': 'off'}, ['--tier=2', '--jit=off']),
    ('tier2-jit-on', {'NEURA_TIER3': 'off'}, ['--tier=2', '--jit=on']),
    ('eager-tier3-off', {'NEURA_TIER_EAGER': '1', 'NEURA_TIER3': 'off'}, ['--jit=on']),
    ('eager-tier3-interp', {'NEURA_TIER_EAGER': '1', 'NEURA_TIER3': 'interp'}, ['--jit=on']),
    ('eager-tier3-native', {'NEURA_TIER_EAGER': '1', 'NEURA_TIER3': 'native'}, ['--jit=on']),
    ('eager-programs', {'NEURA_TIER_EAGER': '1', 'NEURA_TIER_PROGRAMS': '1'}, ['--jit=on']),
    ('eager-check2', {'NEURA_TIER_EAGER': '1', 'NEURA_TIER_CHECK': '2'}, ['--jit=on']),
    ('eager-verify', {'NEURA_TIER_EAGER': '1', 'NEURA_TIER3': 'native', 'NEURA_TIER3_VERIFY': '1'}, ['--jit=on']),
    ('eager-jit-env-off', {'NEURA_TIER_EAGER': '1', 'NEURA_JIT': 'off'}, []),
]
# The collector of a run without --gc, at each tier. The program must also do
# there what `<name>.deopt` says of the mode it repeats.
REPEATED = ('tier0', 'tier1', 'tier2-jit-on', 'eager-tier3-native')
MODES = [(name, environment, [*options, '--gc=auto']) for name, environment, options in AUTOMATIC]
MODES += [(name + '-default-gc', environment, options) for name, environment, options in AUTOMATIC if name in REPEATED]
STATS = re.compile(r'^stats: steps (\d+), peak heap cells (\d+)', re.M)
NATIVE = re.compile(r'^tier: native programs (\d+) ', re.M)
NATIVE_BY_DEFAULT = sys.platform.startswith('linux') and os.uname().machine in ('x86_64', 'amd64')
DEOPTIMIZED = re.compile(r'^tier: native deoptimized (\d+) times', re.M)
DEOPTIMIZED_AT = re.compile(r'^tier: native deoptimized \d+ times at function (\d+) block', re.M)
FUNCTION = re.compile(r'^function f(\d+)\(.*// provenance: (.+)$', re.M)
TRAP = re.compile(r'^.*trap.*$', re.M)


def run(arguments, environment=None):
    env = dict(BASE)
    env.update(environment or {})
    return subprocess.run([str(NEURA), *arguments], capture_output=True, text=True, timeout=TIMEOUT, env=env, encoding='utf-8')


SYMBOL = re.compile(r'^  %\d+ (\w+) ("[^"]*") : (\S+) .*\bat "([^"]+)":(\d+:\d+)$', re.MULTILINE)
VALUE_KINDS = {'parameter', 'local', 'global', 'field', 'function'}


def own_symbols(listing, filename):
    """The value places declared in the fixture's own file: (kind, name, position) to type.

    A `using` resource, and its `$usingN` temporary, is left out: it is checked
    at its initialization in every version (a nil resource trapped there before
    1.21), so a reader of an older file keeps it `C`. The listing does not mark
    the resource's binding; it is the local on the temporary's line."""
    symbols = [(kind, name, kind_type, position) for kind, name, kind_type, path, position in SYMBOL.findall(listing)
               if kind in VALUE_KINDS and pathlib.PurePath(path.replace('\\', '/')).name == filename]
    using_lines = {position.split(':')[0] for kind, name, _, position in symbols
                   if kind == 'local' and re.fullmatch(r'"\$using\d+"', name)}
    return {(kind, name, position): kind_type for kind, name, kind_type, position in symbols
            if not (kind == 'local' and position.split(':')[0] in using_lines)}


def names_reference_type(listing, filename):
    """Whether a value place declared in the fixture's own file names a class,
    interface or any type: what a reader of a file before 1.21 reads as its
    optional (docs/NirFormat.md, Revision 1.21)."""
    references = {re.match(r'[^<]*', kind_type).group() for kind, _, kind_type, _, _ in SYMBOL.findall(listing)
                  if kind in ('class', 'interface')}
    for kind_type in own_symbols(listing, filename).values():
        tokens = set(re.findall(r'[\w$]+#\d+|\bany\b', kind_type))
        if tokens & references or 'any' in tokens or any(token.startswith('class#') for token in tokens):
            return True
    return False


def became_optional(listing, downgraded, filename):
    """Whether a value place of the fixture's own file is read from the 1.15
    copy with one more optional layer than its listing gives it: `C` as `C?`,
    `C?` as `C??`."""
    before = own_symbols(listing, filename)
    after = own_symbols(downgraded, filename)
    return any(after.get(key, '').count('Optional#') > kind_type.count('Optional#') for key, kind_type in before.items())


def own_types_kept(listing, downgraded, filename):
    """Whether every value place of the fixture's own file has the same type,
    symbol numbers aside, in the 1.15 copy: a copy that declares a class is
    linked again, which renumbers it, even when no value place names one."""
    def plain(symbols):
        return {key: re.sub(r'#\d+', '', kind_type) for key, kind_type in symbols.items()}
    return plain(own_symbols(listing, filename)) == plain(own_symbols(downgraded, filename))


def check_minor(module, plain, failures):
    data = bytearray(module.read_bytes())
    minor = int.from_bytes(data[6:8], 'little')
    listing = run(['emit-ir', '--no-optimize', str(module)])
    if listing.returncode != 0:
        failures.append(f'{module.stem}: reading the emitted NeuraIR failed\n{listing.stderr}')
        return
    has_lifetime = LIFETIME.search(listing.stdout) is not None
    if has_lifetime == plain:
        expected = 'no lifetime instructions' if plain else 'a lifetime instruction or generator attribute'
        failures.append(f'{module.stem}: expected {expected} in the emitted NeuraIR')

    older = module.with_suffix('.older.nir')
    if minor == WRITTEN_NON_NULL_MINOR:
        data[6:8] = RELEASED_MINOR.to_bytes(2, 'little')
        older.write_bytes(data)
        downgraded = run(['emit-ir', '--no-optimize', str(older)])
        if downgraded.returncode == 0:
            names = names_reference_type(listing.stdout, module.stem)
            same = downgraded.stdout == listing.stdout
            if names and same:
                failures.append(f'{module.stem}: a 1.15 copy was read with its class types never absent')
            elif not names and not own_types_kept(listing.stdout, downgraded.stdout, module.stem):
                failures.append(f'{module.stem}: a 1.15 copy of a fixture whose own sources name no class, '
                                'interface or any type changed the type of a value')
            elif names and not became_optional(listing.stdout, downgraded.stdout, module.stem):
                failures.append(f'{module.stem}: a 1.15 copy did not read its own class types as optionals')
        elif NON_NULL_ERROR not in downgraded.stderr and not LATER_OPERATION.search(downgraded.stderr):
            failures.append(f'{module.stem}: expected 1.21 to be required by a class, interface or any type, '
                            f'or a later operation by its revision\n{downgraded.stderr}')
    elif EXPRESSIONS.search(listing.stdout):
        if minor != EXPRESSIONS_MINOR:
            failures.append(f'{module.stem}: NeuraIR 1.{minor}, expected 1.{EXPRESSIONS_MINOR}')
    elif plain:
        if minor >= LIFETIME_MINOR:
            failures.append(f'{module.stem}: NeuraIR 1.{minor}, expected a minor below 1.{LIFETIME_MINOR}')
    elif minor != LIFETIME_MINOR:
        failures.append(f'{module.stem}: NeuraIR 1.{minor}, expected 1.{LIFETIME_MINOR}')

    if not plain:
        unsupported_minor = LIFETIME_MINOR - 2
        data[6:8] = unsupported_minor.to_bytes(2, 'little')
        older.write_bytes(data)
        result = run(['build', str(older), '-o', str(older.with_suffix('.nvr'))])
        if result.returncode == 0:
            failures.append(f'{module.stem}: the file marked NeuraIR 1.{unsupported_minor} was accepted')


MINOR_HEADER = re.compile(r'^// minor: (\d+)\n// older: (.+)$', re.MULTILINE)


def check_minimum():
    """The class-free modules: their exact minor, their lifetime operations and the older copy's refusal."""
    failures = []
    sources = sorted(DIRECTORY.glob('*.nra'))
    if not sources:
        sys.exit('no modules')
    with tempfile.TemporaryDirectory() as scratch:
        scratch = pathlib.Path(scratch)
        for source in sources:
            header = MINOR_HEADER.match(source.read_text(encoding='utf-8'))
            if header is None:
                failures.append(f'{source.name}: no "// minor:" and "// older:" lines')
                continue
            expected, refusal = int(header.group(1)), header.group(2)
            module = scratch / (source.stem + '.nir')
            emitted = run(['emit-ir', str(source), '-o', str(module)])
            if emitted.returncode != 0:
                failures.append(f'{source.name}: emit-ir failed\n{emitted.stderr}')
                continue
            data = bytearray(module.read_bytes())
            minor = int.from_bytes(data[6:8], 'little')
            if minor != expected:
                failures.append(f'{source.name}: NeuraIR 1.{minor}, expected 1.{expected}')
            listing = run(['emit-ir', '--no-optimize', str(module)])
            if listing.returncode != 0:
                failures.append(f'{source.name}: reading the emitted NeuraIR failed\n{listing.stderr}')
            elif (LIFETIME.search(listing.stdout) is not None) != (expected == LIFETIME_MINOR):
                failures.append(f'{source.name}: lifetime operations present: '
                                f'{LIFETIME.search(listing.stdout) is not None}, expected {expected == LIFETIME_MINOR}')
            data[6:8] = (expected - 1).to_bytes(2, 'little')
            older = scratch / (source.stem + '.older.nir')
            older.write_bytes(data)
            downgraded = run(['emit-ir', '--no-optimize', str(older)])
            if downgraded.returncode == 0 or refusal not in downgraded.stderr:
                failures.append(f'{source.name}: a copy marked 1.{expected - 1}: expected "{refusal}", got status '
                                f'{downgraded.returncode}\n{downgraded.stderr}')
    for failure in failures:
        print(failure, file=sys.stderr)
    print(f'{len(sources)} modules, {len(failures)} failures')
    return 1 if failures else 0


def main():
    if args.minimum:
        return check_minimum()
    failures = []
    if os.name == 'nt':
        print('NOT RUN: lifetime execution modes that require --jit=on; Windows has no JIT in 0.3.1')
    if SANITIZERS:
        print('NOT RUN: decompiling programs without a .deopt-in check; under the sanitizers it does not fit '
              'the job (the decompiler-* entries run it there)')
    programs = sorted(DIRECTORY.glob('*.expected'))
    if not programs:
        sys.exit('no programs')
    if args.fixture is not None:
        programs = [path for path in programs if path.stem == args.fixture]
        if not programs:
            sys.exit(f'unknown lifetime fixture: {args.fixture}')
    with tempfile.TemporaryDirectory() as scratch:
        scratch = pathlib.Path(scratch)
        for expected_path in programs:
            source = expected_path.with_suffix('.nra')
            expected = expected_path.read_text()
            status_path = expected_path.with_suffix('.status')
            status = int(status_path.read_text()) if status_path.exists() else 0
            deopt_path = expected_path.with_suffix('.deopt')
            deopt_modes = set(deopt_path.read_text().split()) if deopt_path.exists() else set()
            deopt_modes |= {name + '-default-gc' for name in deopt_modes if name in REPEATED}
            # A mode that leaves NEURA_TIER3 unset has native tier 3 only where
            # it is the default, x86-64 Linux (docs/runtime/NVM.md); elsewhere
            # it forms no programs, so only the modes that name tier 3 expect one.
            if not NATIVE_BY_DEFAULT:
                deopt_modes = {mode for mode in deopt_modes if 'NEURA_TIER3' in dict(
                    (name, environment) for name, environment, _ in MODES).get(mode, {})}
            within_path = expected_path.with_suffix('.deopt-in')
            within = within_path.read_text().strip() if within_path.exists() else None
            skip_path = expected_path.with_suffix('.skip')
            skipped = set()
            if skip_path.exists():
                reason, *names = skip_path.read_text().splitlines()
                skipped = {name.strip() for name in names if name.strip()}
                skipped |= {name + '-default-gc' for name in skipped}
                print(f'{source.name}: skips {", ".join(sorted(skipped))}: {reason}')
            generator = YIELD.search(source.read_text()) is not None
            module = scratch / (source.name + '.nir')
            result = run(['emit-ir', str(source), '-o', str(module)])
            if result.returncode != 0:
                failures.append(f'{source.name}: emit-ir failed\n{result.stderr}')
                continue
            builds = {'source': [str(source)], 'unoptimized': ['--no-optimize', str(source)],
                      'nir': [str(module)], 'stripped': ['--no-source-map', str(source)]}
            counts = {}
            for build, arguments in builds.items():
                image = scratch / (source.name + '.' + build + '.nvr')
                result = run(['build', *arguments, '-o', str(image)])
                if result.returncode != 0:
                    failures.append(f'{source.name} {build}: build failed\n{result.stderr}')
                    continue
                listing = scratch / (image.name + '.nvra')
                again = scratch / (image.name + '.again.nvr')
                for command in (['disassemble', str(image), '-o', str(listing)],
                                ['assemble', str(listing), '-o', str(again)]):
                    result = run(command)
                    if result.returncode != 0:
                        failures.append(f'{source.name} {build}: {command[0]} failed\n{result.stderr}')
                if again.exists() and again.read_bytes() != image.read_bytes():
                    failures.append(f'{source.name} {build}: assemble did not give back the image')
                functions = {}
                for flags in ([], ['--no-provenance']) if within or not SANITIZERS else ():
                    result = run(['decompile', *flags, str(image)])
                    if not flags:
                        functions = {int(number): name for number, name in FUNCTION.findall(result.stdout)}
                    if result.returncode != 0 or not result.stdout:
                        failures.append(f'{source.name} {build}: decompile {flags} failed\n{result.stderr}')
                    # The generator state is inferred from names: shown with
                    # them, absent without them.
                    labelled = GENERATOR_STATE in result.stdout
                    if labelled != (generator and not flags and build != 'stripped'):
                        failures.append(f'{source.name} {build}: decompile {flags} '
                                        f'{"shows" if labelled else "does not show"} the generator state')
                observed = {}
                for mode, environment, options in MODES:
                    if mode in skipped or (os.name == 'nt' and '--jit=on' in options):
                        continue
                    result = run(['run', '--stats', '--tier-stats', *options, str(image)], environment)
                    where = f'{source.name} {build} {mode}'
                    if result.stdout != expected:
                        failures.append(f'{where}: output differs\n--- expected\n{expected}--- got\n{result.stdout}'
                                        f'--- stderr\n{result.stderr}')
                    if result.returncode != status:
                        failures.append(f'{where}: exit status {result.returncode}, expected {status}\n{result.stderr}')
                    if 'is not applied' in result.stderr:
                        failures.append(f'{where}: the shadow oracle was not applied\n{result.stderr}')
                    stats = STATS.search(result.stderr)
                    traps = sorted(set(TRAP.findall(result.stderr)) - {line for line in TRAP.findall(result.stderr)
                                                                        if line.startswith('tier:')})
                    observed[mode] = (stats.groups() if stats else None, traps)
                    if mode in deopt_modes and build != 'unoptimized':
                        native = sum(int(n) for n in NATIVE.findall(result.stderr))
                        deoptimized = sum(int(n) for n in DEOPTIMIZED.findall(result.stderr))
                        if native == 0 or deoptimized == 0:
                            failures.append(f'{where}: expected native programs and a deoptimization, found '
                                            f'{native} programs and {deoptimized} deoptimizations\n{result.stderr}')
                        # The innermost frame after the deoptimization, by
                        # its provenance name; the build without names has
                        # none to compare.
                        places = [functions.get(int(number), '?') for number in DEOPTIMIZED_AT.findall(result.stderr)]
                        if within and build != 'stripped' and not any(place.endswith(within) for place in places):
                            failures.append(f'{where}: expected a deoptimization in a function named *{within}, '
                                            f'found {places}\n{result.stderr}')
                reference = observed.get('tier0')
                counts[build] = reference[0] if reference else None
                for mode, value in observed.items():
                    if value != reference:
                        failures.append(f'{source.name} {build}: {mode} gives steps, peak cells and traps '
                                        f'{value}, tier 0 gives {reference}')
            if len({counts.get(build) for build in ('source', 'nir', 'stripped')}) != 1:
                failures.append(f'{source.name}: steps and peak cells differ between builds: {counts}')
            check_minor(module, expected_path.with_suffix('.plain').exists(), failures)
    for failure in failures:
        print(failure, file=sys.stderr)
    print(f'{len(programs)} programs, {len(failures)} failures')
    return 1 if failures else 0


if __name__ == '__main__':
    sys.exit(main())
