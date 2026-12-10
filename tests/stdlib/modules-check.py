#!/usr/bin/env python3
"""Fail when a standard-library module does not check on its own or checks with any warning.

Every module under the library directory is checked alone with `neura check --warn-library`, which also
reports the warnings that a library check otherwise leaves off. The library is expected to be warning-free.
"""

from concurrent.futures import ThreadPoolExecutor
import json
import os
from pathlib import Path
import subprocess
import sys


def main():
    neura = Path(sys.argv[1]).resolve()
    stdlib = Path(sys.argv[2]).resolve()
    sources = sorted(stdlib.rglob("*.nra"))
    if not sources:
        raise SystemExit(f"no Neura standard-library sources under {stdlib}")
    environment = os.environ | {"NEURA_GPU": "off", "NO_COLOR": "1"}
    # One module's limit, scaled as CTest scales the entry's own (NEURA_TEST_TIMEOUT_SCALE, CMakeLists.txt).
    limit = 90 * int(os.environ.get("NEURA_TEST_TIMEOUT_SCALE", "1"))

    def check(source):
        result = subprocess.run(
            [neura, "check", "--error-format=json", "--warn-library", source],
            cwd=source.parent, env=environment, capture_output=True, timeout=limit,
            text=True, encoding="utf-8", errors="replace",
        )
        warnings = []
        for line in result.stderr.splitlines():
            if not line.startswith("{"):
                continue
            diagnostic = json.loads(line)
            if diagnostic.get("severity") == "warning":
                main_span = next(span for span in diagnostic["spans"] if span.get("primary"))
                reported = Path(main_span["file"])
                if not reported.is_absolute():
                    reported = source.parent / reported
                reported = reported.resolve()
                warnings.append((reported, main_span["offset"], diagnostic["code"], diagnostic["rendered"]))
        return source, result, warnings

    sites = {}
    errors = 0
    jobs = min(4, os.cpu_count() or 1)
    with ThreadPoolExecutor(max_workers=jobs) as pool:
        for source, result, warnings in pool.map(check, sources):
            if result.returncode != 0:
                errors += 1
                print(f"{source.relative_to(stdlib)} could not be checked (status {result.returncode})",
                      file=sys.stderr)
                print(result.stderr, file=sys.stderr)
            for file, offset, code, rendered in warnings:
                sites[(file, offset, code)] = rendered
    for key in sorted(sites):
        print(sites[key], file=sys.stderr)
    print(f"{len(sources)} stdlib modules checked, {len(sites)} warning sites, {errors} check failures")
    return int(bool(errors or sites))


if __name__ == "__main__":
    raise SystemExit(main())
