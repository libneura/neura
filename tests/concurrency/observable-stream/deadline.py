"""Build the private virtual-time fixtures in a disposable SDK overlay."""
import argparse
import os
from pathlib import Path
import shutil
import subprocess
import tempfile


def main():
    parser = argparse.ArgumentParser()
    for name in ("neura", "neurac", "stdlib", "fixtures", "check", "work"):
        parser.add_argument(f"--{name}", type=Path, required=True)
    mode_group = parser.add_mutually_exclusive_group()
    mode_group.add_argument("--clock-restart", action="store_true")
    mode_group.add_argument("--async-sleep", action="store_true")
    mode_group.add_argument("--mixed-async", action="store_true")
    mode_group.add_argument("--cancellable-choice", action="store_true")
    args = parser.parse_args()
    args.work.mkdir(parents=True, exist_ok=True)
    with tempfile.TemporaryDirectory(dir=args.work) as temporary:
        root = Path(temporary).resolve()
        bin_dir = root / "bin"
        bin_dir.mkdir()
        shutil.copy2(args.neura, bin_dir / "neura")
        shutil.copy2(args.neurac, bin_dir / "neurac")
        # A relocated installed compiler loads $ORIGIN/../lib/neura;
        # uninstalled SDK builds instead keep libraries beside the binary.
        installed = args.neura.resolve().parent.parent / "lib"
        adjacent = args.neura.resolve().parent / "lib"
        if (installed / "neura").is_dir():
            (root / "lib").symlink_to(installed, target_is_directory=True)
        if adjacent.is_dir():
            (bin_dir / "lib").symlink_to(adjacent, target_is_directory=True)
        stdlib = root / "stdlib"
        shutil.copytree(args.stdlib, stdlib)
        bindings = []
        if args.async_sleep or args.mixed_async:
            bindings.append(("observable-async-sleep", "async-sleep-binding.nra"))
        if args.cancellable_choice:
            bindings.append(("observable-cancellable-sleep", "cancellable-sleep-binding.nra"))
        if not args.async_sleep:
            bindings.append(("observable-deadline-fixture", "deadline-binding.nra"))
        for module, name in bindings:
            binding = stdlib / f"std/concurrent/{module}.nra"
            assert not binding.exists(), "test binding may not replace an installed module"
            shutil.copy2(args.fixtures / name, binding)
        fixture = ("cancellable-host-choice" if args.cancellable_choice else "mixed-async-scope" if args.mixed_async
                   else "async-sleep" if args.async_sleep else "clock-checkpoint" if args.clock_restart else "deadline")
        for mode, flags in (("optimized", []), ("unoptimized", ["--no-optimize"])):
            image = root / f"{fixture}-{mode}.nvr"
            subprocess.run([bin_dir / "neura", "build", *flags, args.fixtures / f"{fixture}.nra", "-o", image],
                           check=True, timeout=30)
            print(f"{mode}:", flush=True)
            if not args.clock_restart:
                subprocess.run([args.check, image], check=True, timeout=20)
                if args.mixed_async:
                    subprocess.run([args.check, image, "--h1-refusal"], check=True, timeout=20,
                                   env={**os.environ, "NEURA_VERIFY_H1_PERSISTENT_HOSTWAIT": "1"})
                continue
            archive = root / f"{mode}.checkpoint"
            subprocess.run([args.check, "capture", image, archive], check=True, timeout=20)
            subprocess.run([args.check, "replay", image, archive], check=True, timeout=20)
            interrupted = root / f"{mode}.interrupted"
            interrupted.write_bytes(archive.read_bytes()[:-1])
            failed = subprocess.run([args.check, "replay", image, interrupted], capture_output=True,
                                    text=True, check=False, timeout=20)
            assert failed.returncode == 1 and not failed.stdout and "invalid event count or length" in failed.stderr, failed
            print("truncated_file_restarts_refused=1", flush=True)


if __name__ == "__main__":
    main()
