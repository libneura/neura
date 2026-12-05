#!/usr/bin/env python3
"""The compiler's thread when its stack cannot be reserved (docs/lang/CoreLanguage.md, "Limits").

A tool that parses or lowers source runs that work on a thread with a 2 GiB stack. Under an address-space limit
of 1.5 GiB (RLIMIT_AS) the reservation fails. Then:

  * every command that compiles ends with status 1 and a message that names the size and what to raise;
  * every other command (an image's disassembly, decompilation, assembly, `explain`, `tags`, `c-bindings`, and the core
    tools' `run` and `inspect-image`) runs on the calling thread and ends as it does without the limit.

Each command also runs without the limit, where it must succeed. Linux only: other systems do not enforce
RLIMIT_AS. A sanitized build cannot start under the limit at all (its shadow memory is reserved first), so the
test is skipped there (status 77).

Usage: compiler-stack-reserve.py <neura>
"""
from __future__ import annotations

import resource
import shutil
import subprocess
import sys
import tempfile
from pathlib import Path

LIMIT = 1536 << 20
MESSAGE = "cannot start the compiler's thread with a stack of 2 GiB"
RAISE = "ulimit -v"
SKIPPED = 77

PROGRAM = """let console = import:Std.Io.Console;
let program = import:Std.Program;

let Main = module:program.Entry (
    export let.override main = func(args: string[]) -> program.ExitCode {
        console.print_line("hello");
        return program.ExitCode.Ok;
    };
);
"""
TESTS = """let Tests = module (
    export let test_nothing = func() { };
);
"""
LSP = (b'Content-Length: 58\r\n\r\n{"jsonrpc":"2.0","id":1,"method":"shutdown","params":null}'
       b'Content-Length: 33\r\n\r\n{"jsonrpc":"2.0","method":"exit"}')

# The commands that parse or lower source, with the standard input each reads.
COMPILING = [
    (["check", "hello.nra"], None),
    (["build", "hello.nra", "-o", "built.nvr"], None),
    (["emit-ir", "hello.nra"], None),
    (["prove", "hello.nra"], None),
    (["test", "tests.nra"], None),
    (["fmt", "--check", "hello.nra"], None),
    (["docs", "hello.nra"], None),
    (["lsp"], LSP),
    (["rename", "renamed.nra", "1:5", "io"], None),
    (["debug", "--stdio"], b""),
]
# The commands that never parse or lower source.
NOT_COMPILING = [
    (["explain", "E0809"], None),
    (["explain", "--list"], None),
    (["tags"], None),
    (["tags", "Internal"], None),
    (["disassemble", "hello.nvr"], None),
    (["decompile", "hello.nvr"], None),
    (["assemble", "hello.nasm", "-o", "assembled.nvr"], None),
    (["c-bindings", "header.h"], None),
    (["run", "hello.nvr"], None),
    (["inspect-image", "--json", "hello.nvr"], None),
]


def limit_address_space() -> None:
    resource.setrlimit(resource.RLIMIT_AS, (LIMIT, LIMIT))


def run(neura: str, directory: Path, arguments: list[str], stdin: bytes | None, limited: bool):
    if arguments[0] == "rename":
        shutil.copyfile(directory / "hello.nra", directory / "renamed.nra")
    result = subprocess.run([neura, *arguments], cwd=directory, input=stdin, capture_output=True, timeout=300,
                            preexec_fn=limit_address_space if limited else None)
    return result.returncode, result.stdout, result.stderr.decode("utf-8", "replace")


def main() -> int:
    if not sys.platform.startswith("linux"):
        print("skipped: only Linux enforces RLIMIT_AS")
        return SKIPPED
    neura = str(Path(sys.argv[1]).resolve())
    problems = []
    with tempfile.TemporaryDirectory() as temporary:
        directory = Path(temporary)
        (directory / "hello.nra").write_text(PROGRAM)
        (directory / "tests.nra").write_text(TESTS)
        (directory / "header.h").write_text("#define ANSWER 42\nint add(int a, int b);\n")
        for arguments in (["build", "hello.nra", "-o", "hello.nvr"], ["disassemble", "hello.nvr", "-o", "hello.nasm"]):
            status, _, stderr = run(neura, directory, arguments, None, False)
            if status != 0:
                print(f"PROBLEM: neura {' '.join(arguments)} failed without a limit: {stderr[:300]}")
                return 1
        status, _, stderr = run(neura, directory, ["explain", "E0809"], None, True)
        if status != 0 and "Sanitizer" in stderr:
            print("skipped: a sanitized build cannot start under an address-space limit")
            return SKIPPED
        for group, commands in (("compiling", COMPILING), ("not compiling", NOT_COMPILING)):
            for arguments, stdin in commands:
                label = f"neura {' '.join(arguments)}"
                status, stdout, stderr = run(neura, directory, arguments, stdin, False)
                print(f"{group}: {label}: without a limit, status {status}")
                if status != 0:
                    problems.append(f"{label} failed without a limit: status {status}: {stderr[:300]}")
                    continue
                limited, limited_stdout, limited_stderr = run(neura, directory, arguments, stdin, True)
                first = limited_stderr.splitlines()[0] if limited_stderr else ""
                print(f"{group}: {label}: at 1.5 GiB, status {limited}: {first[:160]}")
                if group == "compiling":
                    if limited != 1 or MESSAGE not in limited_stderr or RAISE not in limited_stderr:
                        problems.append(f"{label} at 1.5 GiB: expected status 1 and the message naming the stack "
                                        f"and `{RAISE}`, got status {limited}: {limited_stderr[:300]}")
                elif limited != 0 or MESSAGE in limited_stderr or limited_stdout != stdout:
                    problems.append(f"{label} at 1.5 GiB: expected the output it gives without a limit, got status "
                                    f"{limited}: {limited_stderr[:300]}")
    for problem in problems:
        print("PROBLEM:", problem)
    print(f"{len(problems)} problems")
    return 1 if problems else 0


if __name__ == "__main__":
    sys.exit(main())
