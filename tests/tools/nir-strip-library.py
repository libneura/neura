"""Every library file's copy in a .nir is refused without any of its metadata.

A part of the CTest entry backend-nir runs the test
a_library_copy_without_its_metadata_is_refused_at_any_format_version over a
fixed list of library files. This script runs the same test over every file
of the installed library: for each file, every kind of metadata it holds
(each attribute and tag, the overload group, variadic kind, user cast,
singleton instance, host binding, payload names, prepared static constants
and laws) is removed alone and all together, and each copy must be refused
with the reason its kind names (E0707) or by the verifier (E0706). A file
with nothing to remove must be accepted.

Usage: python3 tests/tools/nir-strip-library.py <build directory> <source directory>
"""

import os
from pathlib import Path
import subprocess
import sys


def main():
    if len(sys.argv) != 3:
        print(__doc__.strip().splitlines()[-1], file=sys.stderr)
        return 2
    build = Path(sys.argv[1])
    source = Path(sys.argv[2]).resolve()
    tests = build / ("neura_backend_tests.exe" if os.name == "nt" else "neura_backend_tests")
    environment = dict(os.environ, NEURA_NIR_STRIP_LIBRARY="1")
    result = subprocess.run(
        [str(tests), "nir", str(source), "a_library_copy_without_its_metadata_is_refused_at_any_format_version"],
        env=environment, capture_output=True, text=True)
    sys.stdout.write(result.stdout)
    sys.stderr.write(result.stderr)
    if result.returncode != 0:
        print("nir-strip-library: FAILED", file=sys.stderr)
        return 1
    print("nir-strip-library: passed")
    return 0


if __name__ == "__main__":
    sys.exit(main())
