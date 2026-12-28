#!/usr/bin/env python3
"""Compile the browser runtime's C++ sources with the native compiler, for errors only.

    check-compiles.py --compiler CXX --include DIR... --source-dir DIR SOURCE...

The browser's runtime leaves out what a browser cannot run (threads, native
code, the concurrent collector) by the macro NEURA_WASM_RUNTIME. A change to
the shared sources that uses something left out compiles everywhere but
there. This compiles each SOURCE with the definitions of the browser's build
and produces nothing.

It does not replace the build with the Emscripten SDK: it says nothing about
32-bit sizes, the SDK's headers, linking, the module's size or what it does.
src/wasm/entry.cpp is not among the sources, because it asserts that pointers
have 32 bits.

The exit status is 0 when every source compiles, 1 when one does not, and 2
for a usage error.
"""

from __future__ import annotations

import argparse
import concurrent.futures
import subprocess
import sys
from pathlib import Path

# The second is the SDK's own.
DEFINITIONS = ("-DNEURA_WASM_RUNTIME", "-D__EMSCRIPTEN__")


def main() -> int:
    parser = argparse.ArgumentParser(description="Compile the browser runtime's sources for errors only.")
    parser.add_argument("--compiler", required=True)
    parser.add_argument("--include", required=True, nargs="+")
    parser.add_argument("--source-dir", required=True, type=Path)
    parser.add_argument("sources", nargs="+")
    options = parser.parse_args()
    includes = [f"-I{path}" for path in dict.fromkeys(options.include)]

    def compile_one(source: str) -> subprocess.CompletedProcess[str]:
        return subprocess.run(
            [options.compiler, "-std=c++20", "-fsyntax-only", "-w", *DEFINITIONS, *includes, source],
            cwd=options.source_dir, capture_output=True, text=True, errors="replace", check=False)

    failed = []
    with concurrent.futures.ThreadPoolExecutor(max_workers=2) as pool:
        for source, result in zip(options.sources, pool.map(compile_one, options.sources), strict=True):
            if result.returncode != 0:
                failed.append(source)
                print(f"{source} does not compile for the browser:\n{result.stderr.strip()}", file=sys.stderr)
    print(f"{len(options.sources) - len(failed)} of {len(options.sources)} sources compile for the browser")
    return 1 if failed else 0


if __name__ == "__main__":
    sys.exit(main())
