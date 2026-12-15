#!/usr/bin/env python3
"""Compile and run the internal native HostWait profile without a bound provider."""

import os
from pathlib import Path
import shutil
import subprocess
import sys
import tempfile

HERE = Path(__file__).resolve().parent


def run(neura, neurac, stdlib, fixture):
    env = {key: value for key, value in os.environ.items() if not key.startswith("NEURA_")}
    # A collection has to run while the host frame is parked: the program
    # holds a few hundred cells, far below the default collection window.
    env["NEURA_GC_WINDOW"] = "256"
    with tempfile.TemporaryDirectory(prefix="neura-resident-host-") as scratch:
        sdk = Path(scratch)
        bin_dir = sdk / "bin"
        bin_dir.mkdir()
        for executable in (neura, neurac):
            shutil.copy2(executable, bin_dir / executable.name)
        installed = neura.resolve().parent.parent / "lib"
        adjacent = neura.resolve().parent / "lib"
        if (installed / "neura").is_dir():
            (sdk / "lib").symlink_to(installed, target_is_directory=True)
        if adjacent.is_dir():
            (bin_dir / "lib").symlink_to(adjacent, target_is_directory=True)
        override = sdk / "stdlib"
        shutil.copytree(stdlib, override)
        binding = override / "std" / "service" / "resident-host-fixture.nra"
        binding.parent.mkdir(parents=True, exist_ok=True)
        if binding.exists():
            raise RuntimeError("test import shadows an installed binding")
        shutil.copy2(HERE / "binding.nra", binding)
        for mode, flags in (("optimized", ()), ("unoptimized", ("--no-optimize",))):
            image = sdk / (mode + ".nvr")
            subprocess.run([bin_dir / neura.name, "build", *flags, HERE / "app.nra", "-o", image],
                           env=env, check=True, timeout=30)
            peer_image = sdk / (mode + "-peer.nvr")
            subprocess.run([bin_dir / neura.name, "build", *flags, HERE / "peer.nra", "-o", peer_image],
                           env=env, check=True, timeout=30)
            subprocess.run([fixture, image, peer_image], env=env, check=True, timeout=25)


if __name__ == "__main__":
    run(*(Path(argument).resolve() for argument in sys.argv[1:]))
