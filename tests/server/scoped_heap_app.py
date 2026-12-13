"""Build the one-heap SDK fixture with privately installed scope bindings."""

import argparse
from pathlib import Path
import shutil
import subprocess
import tempfile

import dynamic_scoped_app


def main():
    parser = argparse.ArgumentParser()
    for argument in ("neura", "neurac", "stdlib", "fixtures", "fixture", "work"):
        parser.add_argument(f"--{argument}", type=Path, required=True)
    profiles = parser.add_mutually_exclusive_group()
    profiles.add_argument("--dynamic", action="store_true")
    profiles.add_argument("--prepared-host", type=Path,
                          help="installed host that must reject the scoped fixture profile")
    profiles.add_argument("--prepared-replay", action="store_true")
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
        preview = library / "std" / "service" / "scoped-app.nra"
        preview.parent.mkdir(parents=True, exist_ok=True)
        assert not preview.exists(), "test binding must not shadow a shipped SDK module"
        shutil.copy2(args.fixtures / "scoped-heap-app-binding.nra", preview)
        image = root / "app.nvr"
        source = "dynamic-scoped-app.nra" if args.dynamic or args.prepared_host or args.prepared_replay else "scoped-heap-app.nra"
        subprocess.run([bin_dir / "neura", "build", args.fixtures / source, "-o", image],
                       check=True, timeout=30)
        if args.dynamic:
            dynamic_scoped_app.run(args.fixture, image)
        elif args.prepared_replay:
            result = subprocess.run([args.fixture, image], timeout=45)
            if result.returncode == 77:
                raise SystemExit(77)
            result.check_returncode()
        elif args.prepared_host:
            serial = root / "serial.nvr"
            subprocess.run([bin_dir / "neura", "build", args.fixtures / "mux-bodyless-app.nra", "-o", serial],
                           check=True, timeout=20)
            subprocess.run([args.fixture, image, serial, args.prepared_host], check=True, timeout=20)
        else:
            subprocess.run([args.fixture, image], check=True, timeout=10)


if __name__ == "__main__":
    main()
