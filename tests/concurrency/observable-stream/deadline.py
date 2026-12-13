"""Compile the private deadline primitive using the actual SDK in a disposable overlay."""
import argparse
from pathlib import Path
import shutil
import subprocess
import tempfile


def main():
    parser = argparse.ArgumentParser()
    for name in ("neura", "neurac", "stdlib", "fixtures", "check", "work"):
        parser.add_argument(f"--{name}", type=Path, required=True)
    args = parser.parse_args()
    args.work.mkdir(parents=True, exist_ok=True)
    with tempfile.TemporaryDirectory(dir=args.work) as temporary:
        root = Path(temporary).resolve()
        bin_dir = root / "bin"
        bin_dir.mkdir()
        shutil.copy2(args.neura, bin_dir / "neura")
        shutil.copy2(args.neurac, bin_dir / "neurac")
        libs = args.neura.resolve().parent / "lib"
        if libs.is_dir():
            (bin_dir / "lib").symlink_to(libs, target_is_directory=True)
        stdlib = root / "stdlib"
        shutil.copytree(args.stdlib, stdlib)
        binding = stdlib / "std/concurrent/observable-deadline-fixture.nra"
        assert not binding.exists(), "test binding may not replace an installed module"
        shutil.copy2(args.fixtures / "deadline-binding.nra", binding)
        for mode, flags in (("optimized", []), ("unoptimized", ["--no-optimize"])):
            image = root / f"deadline-{mode}.nvr"
            subprocess.run([bin_dir / "neura", "build", *flags, args.fixtures / "deadline.nra", "-o", image],
                           check=True, timeout=30)
            print(f"{mode}:", flush=True)
            subprocess.run([args.check, image], check=True, timeout=20)


if __name__ == "__main__":
    main()
