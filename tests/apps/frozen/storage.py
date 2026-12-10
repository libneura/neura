"""Check the frozen-storage rules (E0581) inside a copy of the standard library.

#Frozen is accepted only in Std.Collections.Frozen and Std.Ui, so the
fixtures are written into std/ui/ of a temporary copy of the library, next to
a copy of the tool (the tool finds the library beside its own directory).
Each fixture is a class whose storage is used one way; the accepted ones must
check, and each rejected one must report E0581 at the line that leaks.
"""

import os
from pathlib import Path
import shutil
import subprocess
import sys
from tempfile import TemporaryDirectory

NEURA = Path(sys.argv[1]).resolve()
SOURCE = Path(__file__).resolve().parents[3]


def copy_tools(bin_dir: Path) -> None:
    """Copies `neura` with the tools it starts and their shared libraries
    (docs/design/Products030.md), as the build tree lays them out."""
    source = NEURA.parent
    for tool in [NEURA, *sorted(source.glob("neura-*")), source / f"neurac{NEURA.suffix}"]:
        if tool.is_file():
            shutil.copy2(tool, bin_dir / tool.name)
    if (source / "lib/neura").is_dir():
        shutil.copytree(source / "lib/neura", bin_dir / "lib/neura")
ENV = dict(os.environ, NEURA_GPU="off")

FILLED = "last copy: T[list] = new;\n            copy.append(values[0]);\n            storage = copy;"

CASES = [
    # name, constructor body, extra members, expected line or None
    ("filled", FILLED, "export const get = func(i: int) -> T => storage[i];\n"
                       "        export const size = func -> int => storage.length;", None),
    ("literal", "storage = new;", "", None),
    ("parameter", "storage = values;", "", 7),
    ("aliased", "last copy: T[list] = new;\n            last other = copy;\n            storage = copy;", "", 9),
    ("returned", FILLED, "export const raw = func -> T[list] => storage;", 11),
    ("appended", FILLED, "export const add = func(v: T) { storage.append(v); };", 11),
    ("element", FILLED, "export const put = func(v: T) { storage[0] = v; };", 11),
    ("passed", FILLED, "export const give = func(f: func(T[list]) -> void) { f(storage); };", 11),
    ("bound", FILLED, "export const keep = func -> int { last other = storage; return other.length; };", 11),
]

TEMPLATE = """export let Leak = module (
    .[Immutable, Frozen]
    export const Box = class<T> (
        .Frozen
        last storage: T[list];
        export const init = func(values: T[list]) {{
            {init}
        }};
        {members}
    );
);
"""

USER = """import Std.Ui.Leak as leak;
let box = new leak.Box<int32>(new([1]));
"""


def main():
    failures = []
    with TemporaryDirectory() as temporary:
        root = Path(temporary)
        (root / "bin").mkdir()
        tool = root / "bin" / "neura"
        copy_tools(tool.parent)
        shutil.copytree(SOURCE / "stdlib", root / "stdlib")
        user = root / "user.nra"
        user.write_text(USER)
        for name, init, members, line in CASES:
            (root / "stdlib/std/ui/leak.nra").write_text(TEMPLATE.format(init=init, members=members))
            result = subprocess.run([str(tool), "check", "--error-format=short", str(user)],
                                    capture_output=True, text=True, env=ENV)
            if line is None:
                if result.returncode != 0:
                    failures.append(f"{name}: expected acceptance\n{result.stderr}")
            elif result.returncode == 0 or f"leak.nra:{line}:" not in result.stderr or "E0581" not in result.stderr:
                failures.append(f"{name}: expected E0581 at line {line}\n{result.stderr}")
    for failure in failures:
        print(failure, file=sys.stderr)
    print(f"{len(CASES) - len(failures)} of {len(CASES)} frozen-storage cases passed")
    return 1 if failures else 0


if __name__ == "__main__":
    sys.exit(main())
