#!/usr/bin/env python3
"""Build a Linux GCC profile-guided execution core in a new directory."""

import argparse
from concurrent.futures import ThreadPoolExecutor
import hashlib
import http.client
import json
import os
from pathlib import Path
import re
import subprocess
import sys
import time

HERE = Path(__file__).resolve().parent
ROOT = HERE.parents[1]
SERVICE = ROOT / "tests/bench-service"
sys.path.insert(0, str(SERVICE))
from digest_contract import digest_case, validate_digest
from w1 import unique_fields, validate


# Separate inputs from the fixed-work comparison. Train both cold compilation
# and steady-state execution for each program, with the same repetition count.
TRAIN = {
    "collatz": 73177, "mandelbrot": 59, "string-building": 250003,
    "text-split": 8503, "parse-results": 307, "hash-map": 140009,
    "object-churn": 709, "binary-trees": 15, "closures": 251,
    "dispatch": 377, "fannkuch": 8, "matrix-multiply": 67, "nbody": 1733,
    "sha256": 311117, "sieve": 2001017, "sort": 166003, "spectral-norm": 49,
}
ROUTES = {"w1": ROOT / "tests/server/fixtures/test-server.nra", "w4": SERVICE / "w4/digest.nra"}


def environment(build):
    return {**os.environ, "LD_LIBRARY_PATH": str(build / "lib/neura")}


def core(build):
    libraries = list((build / "lib/neura").glob("libneura-core-*.so"))
    if len(libraries) != 1:
        raise RuntimeError(f"expected a single lib/neura/libneura-core-*.so in {build}")
    return libraries[0]


def digest(file):
    return hashlib.sha256(file.read_bytes()).hexdigest()


def artifacts(build):
    return {file.name: digest(file) for file in
            (core(build), build / "neura-run", build / "neura-server-host")}


def prepare(sdk, out):
    subprocess.run(["g++", "-std=c++20", "-O2", "-I", ROOT / "src", HERE / "warm-neura.cpp",
                    core(sdk), "-o", out / "warm-neura"], check=True)
    subprocess.run(["g++", "-c", HERE / "profile-exit.cpp", "-o", out / "profile-exit.o"], check=True)
    images = out / "images"
    images.mkdir()
    sources = {name: HERE / "neura" / f"{name}.nra" for name in TRAIN}
    for name, source in {**sources, **ROUTES}.items():
        subprocess.run([sdk / "neura", "build", source, "-o", images / f"{name}.nvr"],
                       cwd=ROOT, env=environment(sdk), check=True)


def build_runtime(args, generate):
    out = args.out
    build = out / "build"
    profiles = out / "profiles"
    # GCC identifies a translation unit by object path. Reconfigure in
    # place so the second compile finds the first compile's counters.
    flags = "-O3 -DNDEBUG "
    link = ""
    if generate:
        flags += f"-fprofile-generate={profiles} -fprofile-update=atomic"
        link = f"-Wl,--wrap=_Exit {out}/profile-exit.o"
    else:
        flags += f"-fprofile-use={profiles} -fprofile-correction -fprofile-partial-training"
    configure = ["cmake", "-S", ROOT, "-B", build, "-G", "Ninja",
                 "-DCMAKE_C_COMPILER=gcc", "-DCMAKE_CXX_COMPILER=g++", "-DCMAKE_BUILD_TYPE=Release",
                 "-DBUILD_TESTING=OFF", "-DNEURA_SDK=OFF", f"-DCMAKE_CXX_FLAGS_RELEASE={flags}",
                 f"-DCMAKE_EXE_LINKER_FLAGS_RELEASE={link}"]
    if args.sqlite:
        configure.append(f"-DNEURA_SQLITE_AMALGAMATION={args.sqlite}")
    subprocess.run(configure, check=True)
    subprocess.run(["cmake", "--build", build, "--target", "neura-run", "neura-server-host",
                    "--parallel", str(args.jobs)], check=True)
    return flags


def fixed(out, build, name, size, samples):
    run = subprocess.run([out / "warm-neura", out / "images" / f"{name}.nvr", str(size), "2", str(samples),
                          str(10**12), str(2**32)], env=environment(build), capture_output=True, timeout=300)
    if run.returncode or b"profiling error" in run.stderr:
        raise RuntimeError(f"{name} failed in {build}: {run.stderr[-1000:]!r}")
    stats = re.search(rb"stats: steps (\d+), peak heap cells (\d+)", run.stderr)
    if not stats or not run.stdout:
        raise RuntimeError(f"missing output or counters for {name}")
    return {"output_sha256": hashlib.sha256(run.stdout).hexdigest(),
            "steps": int(stats[1]), "peak_heap_cells": int(stats[2])}


def lane(port, name, start, count):
    connection = http.client.HTTPConnection("127.0.0.1", port, timeout=20)
    identities = set()
    try:
        for slot in range(start, start + count):
            query = f"n={slot}"
            if name == "w1":
                connection.request("GET", "/info?" + query)
            else:
                body, expected = digest_case(slot)
                connection.request("POST", "/digest", body, {"Content-Type": "text/plain"})
            reply = connection.getresponse()
            result = reply.status, reply.getheader("Content-Type"), reply.read(1025)
            if name == "w1":
                status, identity = validate(*result, query)
            else:
                status, identity = validate_digest(slot, *result, unique_fields, expected)
            if status != "ok" or identity in identities:
                raise RuntimeError(f"{name} slot {slot} failed the response check")
            identities.add(identity)
    finally:
        connection.close()
    return identities


def serve(out, name, training):
    build = out / "build"
    log = out / f"{name}-{'train' if training else 'check'}.log"
    start, count = (2**30, 24576) if training else (2**30 + 65536, 512)
    cmd = [build / "neura-server-host", "--listen", "127.0.0.1:0", "--max-workers", "64",
           "--max-client-workers", "64", "--isolation=in-process", "--in-process-executors", "2",
           out / "images" / f"{name}.nvr"]
    with log.open("w") as stream:
        host = subprocess.Popen(cmd, env=environment(build), stdout=stream, stderr=stream)
        try:
            deadline = time.monotonic() + 30
            while time.monotonic() < deadline and host.poll() is None:
                text = log.read_text(errors="replace")
                match = re.search(r"listening on http://127\.0\.0\.1:(\d+)", text)
                if match and "neura-server-host: ready" in text.splitlines():
                    break
                time.sleep(0.02)
            else:
                raise RuntimeError(f"server did not start, see {log}")
            with ThreadPoolExecutor(2) as workers:
                lanes = [workers.submit(lane, int(match[1]), name, start + i * count, count) for i in range(2)]
                if len(lanes[0].result() | lanes[1].result()) != 2 * count:
                    raise RuntimeError(f"duplicate {name} response across connections")
        finally:
            host.terminate()
            try:
                host.wait(timeout=30)
            except subprocess.TimeoutExpired:
                host.kill()
                host.wait()
                raise
    if host.returncode or b"profiling error" in log.read_bytes():
        raise RuntimeError(f"server failed at shutdown, see {log}")
    return {"first_input": start, "validated_responses": 2 * count}


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("out", type=Path, help="new directory for build, profiles, images and manifest")
    parser.add_argument("--sdk", type=Path, default=ROOT / "build", help="existing Release SDK build of this revision")
    parser.add_argument("--jobs", type=int, default=2)
    parser.add_argument("--sqlite", type=Path, help="local NEURA_SQLITE_AMALGAMATION zip")
    args = parser.parse_args()
    args.out = out = args.out.resolve()
    if args.sqlite:
        args.sqlite = args.sqlite.resolve(strict=True)
    if sys.platform != "linux" or args.jobs < 1:
        parser.error("use Linux and a positive job count")
    if not re.fullmatch(r"[/a-zA-Z0-9_.+-]+", str(out)):
        parser.error("choose a simple build path without spaces or shell metacharacters")
    sdk = args.sdk.resolve(strict=True)
    if out.exists():
        parser.error("choose a new output directory so counters cannot come from an earlier build")
    out.mkdir(mode=0o700, parents=True)
    prepare(sdk, out)
    build = out / "build"
    report = {"compiler": subprocess.check_output(["g++", "--version"], text=True).splitlines()[0],
              "sdk_sha256": artifacts(sdk), "compiler_sha256": digest(sdk / "neura"),
              "images": {f.stem: digest(f) for f in (out / "images").glob("*.nvr")},
              "fixed": {}, "services": {}}
    if args.sqlite:
        report["sqlite_zip_sha256"] = digest(args.sqlite)
    report["generate_flags"] = build_runtime(args, True)
    report["instrumented_sha256"] = artifacts(build)
    for name, size in TRAIN.items():
        expected = fixed(out, sdk, name, size, 1)
        if fixed(out, build, name, size, 12) != expected:
            raise RuntimeError(f"training mismatch on {name}")
        report["fixed"][name] = {"input": size, "invocations": 14, **expected}
        print("Trained", name, flush=True)
    for name in ROUTES:
        report["services"][name] = {"train": serve(out, name, True)}
        print("Trained", name, flush=True)
    profiles = sorted((out / "profiles").glob("*.gcda"))
    for unit in ("machine.cpp", "tier3_build.cpp", "runner.cpp", "server_host.cpp", "http_reactor.cpp"):
        if not any(p.name.endswith(unit + ".gcda") and p.stat().st_size for p in profiles):
            raise RuntimeError(f"missing training data for {unit}")
    report["profile_files"] = len(profiles)
    report["use_flags"] = build_runtime(args, False)
    for name, size in TRAIN.items():
        actual = fixed(out, build, name, size, 1)
        if any(report["fixed"][name][k] != v for k, v in actual.items()):
            raise RuntimeError(f"optimized build mismatch on {name}")
    for name in ROUTES:
        report["services"][name]["check"] = serve(out, name, False)
    report["optimized_sha256"] = artifacts(build)
    (out / "training.json").write_text(json.dumps(report, indent=2, sort_keys=True) + "\n")
    print("Verified profile-guided runtime in", build)


if __name__ == "__main__":
    main()
