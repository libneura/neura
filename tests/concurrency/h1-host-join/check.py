#!/usr/bin/env python3
"""Compile real scoped NVR with the SDK and compare packet-cut to serial root ownership."""

import os
from pathlib import Path
import re
import shutil
import subprocess
import sys
import tempfile

HERE = Path(__file__).resolve().parent
CUT = re.compile(rb"VM H1 host/join roots: parent=(\d+) child=(\d+) sequence=(\d+) "
                 rb"parent_only=(\d+) provider_only=(\d+) survivors=(\d+) stale_origins=3 retired_packets=2")
RELEASE = re.compile(rb"VM H1 host conversion released: task=(\d+) sequence=(\d+) unwind=(\d+)")


def need(ok, detail):
    if not ok:
        raise RuntimeError(detail)


def main(neura, neurac, stdlib, fixture):
    clean = {k: v for k, v in os.environ.items() if not k.startswith("NEURA_")}
    audit = clean | {"NEURA_VERIFY_VM_ROOTS": "1", "NEURA_VERIFY_H1_HOST_ROOTS": "1"}
    with tempfile.TemporaryDirectory(prefix="neura-h1-host-join-") as directory:
        base = Path(directory)
        bin_dir = base / "bin"
        bin_dir.mkdir()
        shutil.copy2(neura, bin_dir / "neura")
        shutil.copy2(neurac, bin_dir / "neurac")
        libs = neura.resolve().parent / "lib"
        if libs.is_dir():
            (bin_dir / "lib").symlink_to(libs, target_is_directory=True)
        lib = base / "stdlib"
        shutil.copytree(stdlib, lib)
        overlay = lib / "std" / "service" / "root-witness.nra"
        overlay.parent.mkdir(parents=True, exist_ok=True)
        need(not overlay.exists(), "test-only binding shadows shipped SDK")
        shutil.copy2(HERE / "binding.nra", overlay)

        def build(source, name, flags=()):
            image = base / (name + ".nvr")
            subprocess.run([bin_dir / "neura", "build", *flags, source, "-o", image], env=clean, check=True, timeout=30)
            return image

        def run(image, case, env):
            return subprocess.run([fixture, image, case], env=env, capture_output=True, timeout=15)

        for name, flags in (("optimized", ()), ("unoptimized", ("--no-optimize",))):
            image = build(HERE / "app.nra", name, flags)
            for broken, case in ((0, "good-response"), (1, "bad-response")):
                base_run = run(image, case, clean)
                proof = run(image, case, audit)
                need(base_run.returncode == proof.returncode == 0 and base_run.stdout == proof.stdout and
                     not CUT.search(base_run.stderr) and not RELEASE.search(base_run.stderr),
                     (name, case, proof.stderr, base_run.stderr))
                cuts, releases = CUT.findall(proof.stderr), RELEASE.findall(proof.stderr)
                need(len(cuts) == len(releases) == 1, proof.stderr)
                parent, child, seq, frame_only, provider_only, survivors = map(int, cuts[0])
                need(parent != child and child != 0 and min(frame_only, provider_only, survivors) > 0, cuts[0])
                need(tuple(map(int, releases[0])) == (child, seq, broken), releases[0])
                print(name, case, cuts[0], releases[0], proof.stdout.strip())

        import_only = run(image, "good-response", clean | {"NEURA_VERIFY_H1_HOST_ROOTS": "1"})
        wrong_tier = run(image, "wrong-tier", audit)
        for outcome in (import_only, wrong_tier):
            need(outcome.returncode and b"requires NEURA_VERIFY_VM_ROOTS, task tier 0" in outcome.stderr and
                 not CUT.search(outcome.stderr), outcome.stderr)
        started = build(HERE.parent / "started-native.nra", "started-refusal")
        denied = run(started, "started", audit)
        need(denied.returncode and b"does not support started requests" in denied.stderr and not CUT.search(denied.stderr),
             denied.stderr)


if __name__ == "__main__":
    main(*map(Path, sys.argv[1:]))
