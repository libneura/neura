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


PUBLISHED = re.compile(rb"VM H1 persistent HostWait publish: task=(\d+) sequence=(\d+) roots=(\d+)")
PARKED = re.compile(rb"VM H1 persistent HostWait collect: packets=(\d+) exclusive=(\d+) survivors=(\d+)")
CAPACITY = re.compile(rb"VM H1 persistent HostWait capacity: task=(\d+) sequence=(\d+) canonical=1")
REUSED = re.compile(rb"VM H1 persistent HostWait reuse: slot=(\d+) previous=(\d+) current=(\d+) old_rejected=1")
CLOSING = re.compile(rb"VM H1 persistent HostWait collect: packets=(\d+) exclusive=(\d+) "
                     rb"survivors=(\d+) closing=([1-9]\d*)")
CANCELLED_RETIRED = re.compile(rb"VM H1 persistent HostWait retire: task=(\d+) sequence=(\d+) "
                                rb"terminal=0 stale_rejected=1 cancelled=1")
RETIRED = re.compile(rb"VM H1 persistent HostWait retire: task=(\d+) sequence=(\d+) terminal=(\d+) stale_rejected=1")


def need(ok, detail):
    if not ok:
        raise RuntimeError(detail)


def main(neura, neurac, stdlib, fixture):
    clean = {k: v for k, v in os.environ.items() if not k.startswith("NEURA_")}
    # Collections have to reenter host-value allocation: the programs hold a
    # few hundred cells, far below the default collection window.
    clean["NEURA_GC_WINDOW"] = "256"
    audit = clean | {"NEURA_VERIFY_VM_ROOTS": "1", "NEURA_VERIFY_H1_HOST_ROOTS": "1"}
    with tempfile.TemporaryDirectory(prefix="neura-h1-host-join-") as directory:
        base = Path(directory)
        bin_dir = base / "bin"
        bin_dir.mkdir()
        shutil.copy2(neura, bin_dir / "neura")
        shutil.copy2(neurac, bin_dir / "neurac")
        # A relocated installed compiler loads $ORIGIN/../lib/neura;
        # uninstalled SDK builds instead keep libraries beside the binary.
        installed = neura.resolve().parent.parent / "lib"
        adjacent = neura.resolve().parent / "lib"
        if (installed / "neura").is_dir():
            (base / "lib").symlink_to(installed, target_is_directory=True)
        if adjacent.is_dir():
            (bin_dir / "lib").symlink_to(adjacent, target_is_directory=True)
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

            for broken, case in ((0, "observed-good"), (1, "observed-bad")):
                observation = run(image, case, audit)
                need(observation.returncode == 0 and
                     f"host settlement: completions=1 wakes={1 - broken} ".encode() in observation.stdout and
                     len(CUT.findall(observation.stderr)) == len(RELEASE.findall(observation.stderr)) == 1,
                     (name, case, observation.stdout, observation.stderr))
                print(name, case, observation.stdout.strip())

            persistent_image = build(HERE / "persistent.nra", name + "-persistent", flags)
            detached = audit | {"NEURA_VERIFY_H1_PERSISTENT_HOSTWAIT": "1"}
            fleet = run(persistent_image, "persistent-fleet", clean)
            denied_fleet = run(persistent_image, "persistent-fleet", detached)
            need(fleet.returncode == 0 and b"ordinary fleet admitted" in fleet.stdout and
                 denied_fleet.returncode != 0 and
                 b"persistent HostWait custody is unavailable inside a fleet" in denied_fleet.stderr and
                 not PUBLISHED.search(denied_fleet.stderr), (fleet.stdout, fleet.stderr, denied_fleet.stderr))
            for terminal, case in ((0, "persistent-good"), (0, "persistent-bad"),
                                   (1, "persistent-terminal"), (1, "persistent-destroying")):
                base_run = run(persistent_image, case, clean)
                proof = run(persistent_image, case, detached)
                published, retired = PUBLISHED.search(proof.stderr), RETIRED.search(proof.stderr)
                cuts = list(PARKED.finditer(proof.stderr))
                need(base_run.returncode == proof.returncode == 0 and base_run.stdout == proof.stdout,
                     (name, case, proof.stderr, base_run.stderr, proof.stdout, base_run.stdout))
                need(not PUBLISHED.search(base_run.stderr) and not PARKED.search(base_run.stderr) and
                     not RETIRED.search(base_run.stderr), base_run.stderr)
                need(len(PUBLISHED.findall(proof.stderr)) == len(RETIRED.findall(proof.stderr)) == 1 and
                     cuts and published.start() < cuts[0].start() <= cuts[-1].start() < retired.start() and
                     published.groups()[:2] == retired.groups()[:2] and
                     int(published[3]) > 0 and int(retired[3]) == terminal and
                     all(int(cut[1]) == 1 and min(int(cut[2]), int(cut[3])) > 0 for cut in cuts), proof.stderr)
                print(name, case, "parked cuts", len(cuts), retired.groups(), proof.stdout.strip())

            bounded_image = build(HERE / "persistent-capacity.nra", name + "-capacity", flags)
            base_run = run(bounded_image, "persistent-capacity", clean)
            proof = run(bounded_image, "persistent-capacity", detached)
            need(base_run.returncode == proof.returncode == 0 and base_run.stdout == proof.stdout and
                 b"exact provider order: 4 3 2 1 0 5" in proof.stdout, (proof.stderr, base_run.stderr))
            published = PUBLISHED.findall(proof.stderr)
            retired = RETIRED.findall(proof.stderr)
            capacity = CAPACITY.findall(proof.stderr)
            reused = REUSED.findall(proof.stderr)
            collected = PARKED.findall(proof.stderr)
            need([int(seq) for _, seq, _ in published] == [0, 1, 2, 3, 5] and
                 [int(seq) for _, seq, _ in retired] == [3, 2, 1, 0, 5] and
                 set((task, seq) for task, seq, _ in published) == set((task, seq) for task, seq, _ in retired) and
                 all(int(roots) > 0 for _, _, roots in published) and all(flag == b"0" for _, _, flag in retired) and
                 len(capacity) == 1 and capacity[0][1] == b"4" and len(reused) == 1 and
                 int(reused[0][1]) in range(4) and reused[0][2] == b"5" and
                 {b"1", b"4"}.issubset(packets for packets, _, _ in collected) and
                 all(min(int(exclusive), int(survivors)) > 0 for _, exclusive, survivors in collected), proof.stderr)
            print(name, "persistent-capacity", reused, proof.stdout.strip())

            cancel_image = build(HERE / "persistent-cancel.nra", name + "-cancel", flags)
            for reason in ("explicit", "deadline"):
                for outcome in ("cancelled", "ready"):
                    case = "host-cancel-" + reason + "-" + outcome
                    base_run = run(cancel_image, case, clean)
                    proof = run(cancel_image, case, detached)
                    need(base_run.returncode == proof.returncode == 0 and base_run.stdout == proof.stdout and
                         not CLOSING.search(base_run.stderr) and not CANCELLED_RETIRED.search(base_run.stderr),
                         (name, case, proof.stderr, base_run.stderr))
                    publication = list(PUBLISHED.finditer(proof.stderr))
                    closing = list(CLOSING.finditer(proof.stderr))
                    revoked = list(CANCELLED_RETIRED.finditer(proof.stderr))
                    need(len(publication) == len(RETIRED.findall(proof.stderr)) == 2 and len(revoked) == 1 and
                         publication[0][1] == b"0" and int(publication[1][1]) > 0 and closing and
                         publication[1].start() < closing[0].start() <= closing[-1].start() < revoked[0].start() and
                         revoked[0].groups() == publication[1].groups()[:2] and
                         all(int(cut[1]) >= 1 and int(cut[2]) > 0 and cut[4] == b"1" for cut in closing), proof.stderr)
                    print(name, case, "closing cuts", len(closing), proof.stdout.strip())

        persistent_only = run(persistent_image, "persistent-good", clean | {"NEURA_VERIFY_H1_PERSISTENT_HOSTWAIT": "1"})
        need(persistent_only.returncode and b"persistent HostWait custody requires the H1 root audit" in
             persistent_only.stderr and not PUBLISHED.search(persistent_only.stderr), persistent_only.stderr)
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
