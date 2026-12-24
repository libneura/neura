#!/usr/bin/env python3
"""No source detaches a thread itself: util/detached_thread.hpp starts one that is detached from its first moment."""

from pathlib import Path
import re
import sys

HELPER = "util/detached_thread.hpp"
# The end of a thread made in place, a variable named as a thread, and the C function.
DETACH = re.compile(r"\}\s*\)\s*\.\s*detach\s*\(|\bthread\w*\s*(\([^;]*\))?\s*\.\s*detach\s*\(|\bpthread_detach\b")


def main():
    root = Path(sys.argv[1])
    found = 0
    for path in sorted(root.rglob("*")):
        if path.suffix not in (".cpp", ".hpp", ".c", ".h", ".inc") or path.relative_to(root).as_posix() == HELPER:
            continue
        text = path.read_text(encoding="utf-8", errors="replace")
        for match in DETACH.finditer(text):
            found += 1
            line = text.count("\n", 0, match.start()) + 1
            print(f"{path}:{line}: a thread is detached after its start; use {HELPER}")
    return 1 if found else 0


if __name__ == "__main__":
    sys.exit(main())
