"""Compile the same App for both private record-startup paths."""
import argparse
from pathlib import Path
import shutil
import subprocess
import tempfile


def main():
    parser = argparse.ArgumentParser()
    for argument in ("neura", "neurac", "stdlib", "fixtures", "fixture", "work"):
        parser.add_argument(f"--{argument}", type=Path, required=True)
    parser.add_argument("--owned-tree", action="store_true")
    args = parser.parse_args()
    args.work.mkdir(parents=True, exist_ok=True)
    with tempfile.TemporaryDirectory(dir=args.work) as temporary:
        root = Path(temporary).resolve()
        bin_dir = root / "bin"
        bin_dir.mkdir()
        shutil.copy2(args.neura, bin_dir / "neura")
        shutil.copy2(args.neurac, bin_dir / "neurac")
        shared_libs = args.neura.resolve().parent / "lib"
        if shared_libs.is_dir():
            (bin_dir / "lib").symlink_to(shared_libs, target_is_directory=True)
        library = root / "stdlib"
        shutil.copytree(args.stdlib, library)
        profile, name = ("tree", "treeseed") if args.owned_tree else ("record", "recordseed")
        binding = library / "std" / "service" / f"{name}.nra"
        binding.parent.mkdir(parents=True, exist_ok=True)
        assert not binding.exists(), "private record fixture must not shadow an installed module"
        shutil.copy2(args.fixtures / f"initialized-{profile}-binding.nra", binding)

        def build(source, name):
            image = root / f"{name}.nvr"
            subprocess.run([bin_dir / "neura", "build", "--no-optimize", source, "-o", image],
                           check=True, timeout=20)
            return image

        app = build(args.fixtures / f"initialized-{profile}-app.nra", "app")
        donor = args.fixtures / f"initialized-{profile}-donor.nra"
        pure = build(donor, "pure")
        source = donor.read_text()
        if args.owned_tree:
            original = "const startup_record = func(config: int64) -> seedtree.Root => seedtree.create(config);"
            assert source.count(original) == 1
            replacements = [
                ("ambient", """const startup_record = func(config: int64) -> seedtree.Root {
    return match (program.Environment.get("NEURA_FIXTURE_TREE")) {
        program.Environment.Lookup.Found(_) => seedtree.create(config + 1),
        _ => seedtree.create(config),
    };
};"""),
                ("extra", """const startup_record = func(config: int64) -> seedtree.Root {
    last other = seedtree.create(1);
    if (config < 0) { return other; }
    return seedtree.create(config);
};"""),
            ]
            invalid = []
            for name, replacement in replacements:
                path = root / f"{name}.nra"
                path.write_text(source.replace(original, replacement))
                invalid.append(build(path, name))
            subprocess.run([args.fixture, "--owned-tree", app, pure, *invalid], check=True, timeout=12)
            return
        original = "const startup_record = func(config: int64) -> seedrecord.Cell => seedrecord.create(config);"
        assert source.count(original) == 1
        cases = [
            ("ambient", """const startup_record = func(config: int64) -> seedrecord.Cell {
    return match (program.Environment.get("NEURA_FIXTURE_RECORD")) {
        program.Environment.Lookup.Found(_) => seedrecord.create(config + 1),
        _ => seedrecord.create(config),
    };
};"""),
            ("reference", """const ReferenceCell = class (
    let value: int64;
    let name: string;
    export const init = func(input: int64) { value = input; name = "reference"; };
    export const left_value = func() -> int64 => value;
);
const startup_record = func(config: int64) -> ReferenceCell => new ReferenceCell(config);"""),
            ("inherited", """let EmptyParent = class (
    export const init = func() {};
);
const DerivedPair = class : EmptyParent (
    let a: int64;
    let b: int64;
    export const init = func(value: int64) { super.init(); a = value; b = value + 1; };
    export const left_value = func() -> int64 => a;
);
const startup_record = func(config: int64) -> DerivedPair => new DerivedPair(config);"""),
            ("second", """const startup_record = func(config: int64) -> seedrecord.Cell {
    last extra = seedrecord.create(1);
    if (config < 0) { return extra; }
    return seedrecord.create(config);
};"""),
        ]
        invalid = []
        for name, replacement in cases:
            path = root / f"{name}.nra"
            path.write_text(source.replace(original, replacement))
            invalid.append(build(path, name))
        subprocess.run([args.fixture, app, pure, *invalid], check=True, timeout=12)


if __name__ == "__main__":
    main()
