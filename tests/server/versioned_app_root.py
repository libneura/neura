"""Build an SDK App against a private library overlay for internal host bindings."""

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
        preview = library / "std" / "service" / "preview-root.nra"
        preview.parent.mkdir(parents=True, exist_ok=True)
        if preview.exists():
            raise RuntimeError("test binding must not shadow a shipped SDK module")
        shutil.copy2(args.fixtures / "versioned-app-root-binding.nra", preview)
        external = preview.with_name("preview-external.nra")
        assert not external.exists(), "test binding must not shadow a shipped SDK module"
        shutil.copy2(args.fixtures / "versioned-app-external-binding.nra", external)
        images = []
        for fixture in ("versioned-app-root", "versioned-app-external"):
            image = root / f"{fixture}.nvr"
            subprocess.run([bin_dir / "neura", "build", args.fixtures / f"{fixture}.nra", "-o", image],
                           check=True, timeout=30)
            images.append(image)
        subprocess.run([args.fixture, *images], check=True, timeout=15)


if __name__ == "__main__":
    main()
