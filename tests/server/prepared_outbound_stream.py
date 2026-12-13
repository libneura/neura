"""Build actual Std.App images for the private outbound credit proof."""

import argparse
from pathlib import Path
import subprocess


def main():
    parser = argparse.ArgumentParser()
    for arg in ("neura", "fixture", "source", "work"):
        parser.add_argument(f"--{arg}", type=Path, required=True)
    args = parser.parse_args()
    args.work.mkdir(parents=True, exist_ok=True)
    images = []
    for source in (args.source, args.source.with_name("prepared-config-boundary.nra")):
        image = (args.work / f"{source.stem}.nvr").resolve()
        subprocess.run([args.neura, "build", source, "-o", image], check=True, timeout=25)
        images.append(image)
    result = subprocess.run([args.fixture, *images], timeout=25)
    if result.returncode == 77:
        raise SystemExit(77)
    result.check_returncode()


if __name__ == "__main__":
    main()
