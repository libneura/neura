"""Compile real SDK fixtures with a private seed capability overlay."""

import argparse
from pathlib import Path
import shutil
import subprocess
import tempfile


def main():
    parser = argparse.ArgumentParser()
    for argument in ("neura", "neurac", "stdlib", "fixtures", "fixture", "work"):
        parser.add_argument(f"--{argument}", type=Path, required=True)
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
        binding = library / "std" / "service" / "seed.nra"
        binding.parent.mkdir(parents=True, exist_ok=True)
        assert not binding.exists(), "fixture binding must not shadow a shipped module"
        shutil.copy2(args.fixtures / "initialized-app-seed-binding.nra", binding)

        def build(source, name, *options):
            image = root / f"{name}.nvr"
            subprocess.run([bin_dir / "neura", "build", *options, source, "-o", image],
                           check=True, timeout=20)
            return image

        app = build(args.fixtures / "initialized-app-seed.nra", "app")
        initializer = args.fixtures / "initialized-seed-function.nra"
        pure = build(initializer, "pure", "--no-optimize")
        code = initializer.read_text()
        expression = "const helper = func(value: int64) -> int64 => value % 97;"
        cases = [
            ("ambient", code.replace(expression, """const helper = func(value: int64) -> int64 {
    return match (program.Environment.get("NEURA_FIXTURE_SEED")) {
        program.Environment.Lookup.Found(_) => value + 1,
        _ => value % 97,
    };
};""")),
            ("stateful", code.replace(expression, """let shared: int64 = 0;
const helper = func(value: int64) -> int64 {
    shared += value % 97;
    return shared;
};""")),
            ("allocation", code.replace(expression, """const helper = func(value: int64) -> int64 {
    let entries: List<int64> = new;
    entries.append(value);
    return entries.length as int64;
};""")),
            ("concurrent", code.replace("state += helper(index + config);", """scope {
            last pending = spawn helper(index + config);
            state += pending.join();
        }""")),
        ]
        negatives = []
        for name, source in cases:
            path = root / f"{name}.nra"
            path.write_text(source)
            negatives.append(build(path, name, "--no-optimize"))
        subprocess.run([args.fixture, app, pure, *negatives], check=True, timeout=12)


if __name__ == "__main__":
    main()
