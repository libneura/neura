#!/usr/bin/env python3
"""What the commands do with what stands at an output path (docs/lang/Tooling.md, Output files).

A regular file or a symbolic link at `-o` or `--record` is replaced by a new
file. A character device or a FIFO is written in place and stays what it is:
when it was replaced as well, `neura build PROGRAM -o /dev/null`, run as root,
left an ordinary file at /dev/null. Anything else is refused, with the path and
what it is. The commands that edit files where they are,
`check --fix`, `check --swap-equality` and `fmt --write`, and the bundle
directory of a project build, refuse a device or a FIFO.

Every path is in a new temporary directory, but for a pseudoterminal's, which
no process can replace. The test never names a device of the system: as root it
makes its own nodes with mknod, and otherwise says that those cases are not run.

Usage: output-destinations.py <neura> <source directory> [--native]
"""

import os
from pathlib import Path
import pty
import shutil
import socket
import stat
import subprocess
import sys
import tempfile
import threading
import tty

NEURA = Path(sys.argv[1]).resolve()
SOURCE = Path(sys.argv[2]).resolve()
NATIVE = "--native" in sys.argv[3:]
ENV = dict(os.environ, NEURA_GPU="off")

PROGRAM = """import Std.Io.Console as console;
import Std.Program as program;

let Main = module:program.Entry (
    export override let main = func(args: string[]) -> program.ExitCode {
        console.print_line("written");
        return program.ExitCode.Ok;
    };
);
"""

STYLED = """import Std.Io.Console as console;
import Std.Program as program;

const Sheet = css {
    body { color: red; }
};

let Main = module:program.Entry (
    export override let main = func(args: string[]) -> program.ExitCode {
        console.print_line("styled");
        return program.ExitCode.Ok;
    };
);
"""

failures = []


def check(condition, what):
    print(("ok   " if condition else "FAIL ") + what.rstrip())
    if not condition:
        failures.append(what)


def not_run(what):
    print("not run: " + what)


def neura(*args, timeout=300):
    """A command that waits for a FIFO it should not open is stopped, and fails its checks."""
    command = [str(NEURA), *map(str, args)]
    try:
        return subprocess.run(command, env=ENV, stdin=subprocess.DEVNULL, capture_output=True, text=True,
                              timeout=timeout)
    except subprocess.TimeoutExpired:
        return subprocess.CompletedProcess(command, None, "", f"stopped after {timeout} s")


def build(*args):
    result = neura(*args)
    if result.returncode != 0:
        sys.exit(f"neura {' '.join(map(str, args))} returned {result.returncode}\n{result.stdout}{result.stderr}")


def names(directory):
    return sorted(entry.name for entry in directory.iterdir())


class Reader:
    """Collects what is written to a FIFO, or `size` bytes of a pseudoterminal, in a thread."""

    def __init__(self, descriptor, size=None):
        self.descriptor, self.size, self.data = descriptor, size, b""
        self.thread = threading.Thread(target=self.read, daemon=True)
        self.thread.start()

    def read(self):
        while self.size is None or len(self.data) < self.size:
            try:
                part = os.read(self.descriptor, 65536)
            except OSError:
                return
            if not part:
                return
            self.data += part

    def result(self):
        self.thread.join(30)
        return self.data


def to_fifo(directory, *command):
    """Runs `command` with the path of a new FIFO appended; its result, the bytes a reader got, whether it stays."""
    fifo = directory / "fifo"
    os.mkfifo(fifo, 0o600)
    # A second writer, held here, so that the reader waits for the command
    # and sees the end only once this one is closed too.
    reading = os.open(fifo, os.O_RDONLY | os.O_NONBLOCK)
    holding = os.open(fifo, os.O_WRONLY)
    os.set_blocking(reading, True)
    reader = Reader(reading)
    try:
        result = neura(*command, fifo)
    finally:
        os.close(holding)
    data = reader.result()
    os.close(reading)
    stays = stat.S_ISFIFO(os.lstat(fifo).st_mode) and names(directory) == ["fifo"]
    return result, data, stays


def to_terminal(expected, *command):
    """As to_fifo, with a pseudoterminal: a character device that needs no privilege."""
    master, slave = pty.openpty()
    tty.setraw(slave)
    path = os.ttyname(slave)
    reader = Reader(master, len(expected))
    result = neura(*command, path)
    data = reader.result() if result.returncode == 0 else b""
    stays = stat.S_ISCHR(os.lstat(path).st_mode)
    os.close(slave)
    os.close(master)
    return result, data, stays


def in_place(work, commands):
    for number, (what, command, expected) in enumerate(commands):
        directory = work / f"fifo-{number}"
        directory.mkdir()
        result, data, stays = to_fifo(directory, *command)
        check(result.returncode == 0 and data == expected, f"{what}: a FIFO receives the output {result.stderr}")
        check(stays, f"{what}: the FIFO stays, with nothing beside it")
    what, command, expected = commands[0]
    result, data, stays = to_terminal(expected, *command)
    check(result.returncode == 0 and data == expected, f"{what}: a character device receives the output {result.stderr}")
    check(stays, f"{what}: the character device stays")


def device_nodes(work, commands):
    directory = work / "devices"
    directory.mkdir()
    null, disk = directory / "null", directory / "disk"
    try:
        os.mknod(null, stat.S_IFCHR | 0o600, os.makedev(1, 3))
        os.mknod(disk, stat.S_IFBLK | 0o600, os.makedev(7, 250))
        os.close(os.open(null, os.O_WRONLY))
    except OSError as error:
        not_run(f"device nodes need root and a file system that allows them: {error}")
        return
    if not sys.platform.startswith("linux"):
        not_run("the numbers of the null device are Linux's")
        return
    null.chmod(0o622)
    before = os.lstat(null)
    for what, command, _ in commands:
        result = neura(*command, null)
        after = os.lstat(null)
        check(result.returncode == 0 and (after.st_ino, after.st_mode, after.st_rdev) ==
              (before.st_ino, before.st_mode, before.st_rdev) and names(directory) == ["disk", "null"],
              f"{what}: a null device keeps its node and its mode {result.stderr}")
        result = neura(*command, disk)
        check(result.returncode == 1 and f"cannot write {disk}: it is a block device" in result.stderr
              and stat.S_ISBLK(os.lstat(disk).st_mode) and names(directory) == ["disk", "null"],
              f"{what}: a block device is refused {result.stderr}")


def refused(work, commands):
    directory = work / "refused"
    directory.mkdir()
    inside = directory / "directory"
    inside.mkdir()
    listener = socket.socket(socket.AF_UNIX)
    here = os.getcwd()
    os.chdir(directory)  # a socket's path has a short limit
    listener.bind("socket")
    os.chdir(here)
    for what, command, _ in commands:
        for name, kind in (("directory", "a directory"), ("socket", "a socket")):
            result = neura(*command, directory / name)
            check(result.returncode == 1 and f"cannot write {directory / name}: it is {kind}" in result.stderr,
                  f"{what}: {kind} is refused by name {result.stderr}")
    check(inside.is_dir() and stat.S_ISSOCK(os.lstat(directory / "socket").st_mode)
          and names(directory) == ["directory", "socket"], "what was refused is untouched, with nothing beside it")
    listener.close()


def replaced(work, commands):
    for number, (what, command, expected) in enumerate(commands):
        directory = work / f"replaced-{number}"
        directory.mkdir()
        # A second name of the old file shows whether it was written in place.
        output, old = directory / "output", directory / "old"
        output.write_bytes(b"before")
        os.link(output, old)
        result = neura(*command, output)
        check(result.returncode == 0 and output.read_bytes() == expected and old.read_bytes() == b"before"
              and names(directory) == ["old", "output"], f"{what}: a regular file is replaced {result.stderr}")

        target, link = directory / "target", directory / "link"
        target.write_bytes(b"kept")
        link.symlink_to("target")
        result = neura(*command, link)
        check(result.returncode == 0 and not link.is_symlink() and link.read_bytes() == expected
              and target.read_bytes() == b"kept", f"{what}: a symbolic link is replaced, not followed {result.stderr}")

        fifo = directory / "fifo"
        os.mkfifo(fifo)
        link.unlink()
        link.symlink_to("fifo")
        result = neura(*command, link)
        check(result.returncode == 0 and not link.is_symlink() and link.read_bytes() == expected
              and stat.S_ISFIFO(os.lstat(fifo).st_mode), f"{what}: so is a link to a FIFO {result.stderr}")

        result = neura(*command, directory / "new")
        check(result.returncode == 0 and (directory / "new").read_bytes() == expected
              and names(directory) == ["fifo", "link", "new", "old", "output", "target"],
              f"{what}: a new file is written, and no temporary stays {result.stderr}")


def beside(work):
    """A program with a stylesheet has files that go beside its image, and nothing is beside a stream."""
    directory = work / "styled"
    directory.mkdir()
    source = work / "styled.nra"
    source.write_text(STYLED)
    build("build", source, "-o", directory / "styled.nvr")
    check((directory / "styled.nvr.styles.json").exists(), "a stylesheet goes beside a regular image")
    stream = work / "styled-stream"
    stream.mkdir()
    result, data, stays = to_fifo(stream, "build", source, "-o")
    check(result.returncode == 1 and data == b"" and stays
          and f"cannot write {stream / 'fifo'}: it is a FIFO" in result.stderr and "stylesheets" in result.stderr,
          f"a program with a stylesheet is refused before anything is written {result.stderr}")


def edited(work):
    """The commands that write a source back where it is do not read a FIFO to replace it."""
    directory = work / "edited"
    directory.mkdir()
    fifo, link = directory / "source.nra", directory / "link.nra"
    os.mkfifo(fifo)
    link.symlink_to("source.nra")
    result = neura("fmt", "--write", fifo, timeout=60)
    check(result.returncode == 1 and f"cannot write {fifo}: it is a FIFO" in result.stderr,
          f"fmt --write refuses a FIFO {result.stderr}")
    for option in ("--fix", "--swap-equality"):
        for source, what in ((fifo, "a FIFO"), (link, "a link to a FIFO")):
            result = neura("check", option, source, timeout=60)
            check(result.returncode == 1 and "not a regular input file: " in result.stderr,
                  f"check {option} refuses {what} {result.stderr}")
    check(stat.S_ISFIFO(os.lstat(fifo).st_mode) and names(directory) == ["link.nra", "source.nra"],
          "the FIFO of an edit stays")


def bundle(work):
    directory = work / "bundle"
    directory.mkdir()
    fifo = directory / "out"
    os.mkfifo(fifo)
    # A copy, because the build writes the project's lock.
    project = work / "project"
    shutil.copytree(SOURCE / "tests/project/build/app", project)
    result = neura("build", "--project", project / "neura.toml", "--target", "server", "--update-lock", "--out", fifo)
    check(result.returncode == 1 and "E1029" in result.stderr and str(fifo) in result.stderr
          and "it is a FIFO" in result.stderr, f"a project build refuses a FIFO as its bundle {result.stderr}")
    check(stat.S_ISFIFO(os.lstat(fifo).st_mode) and names(directory) == ["out"], "the FIFO of a bundle stays")


def main():
    with tempfile.TemporaryDirectory(prefix="neura-output-") as scratch:
        work = Path(scratch).resolve()
        program, image, assembly = work / "program.nra", work / "program.nvr", work / "program.nvra"
        trace, module = work / "program.trace", work / "program.nir"
        program.write_text(PROGRAM)
        build("build", program, "-o", image)
        build("disassemble", image, "-o", assembly)
        build("emit-ir", program, "-o", module)
        build("run", "--record", trace, image)
        # Each command, without the output path that ends it, and what it writes.
        commands = [
            ("build", ("build", program, "-o"), image.read_bytes()),
            ("emit-ir", ("emit-ir", program, "-o"), module.read_bytes()),
            ("disassemble", ("disassemble", image, "-o"), assembly.read_bytes()),
            ("assemble", ("assemble", assembly, "-o"), image.read_bytes()),
            ("run --record", ("run", image, "--record"), trace.read_bytes()),
        ]
        if NATIVE:
            executable = work / "program"
            build("build", "--native", image, "-o", executable)
            check(os.access(executable, os.X_OK), "a native executable is executable")
            commands.append(("build --native", ("build", "--native", image, "-o"), executable.read_bytes()))
        in_place(work, commands)
        device_nodes(work, commands)
        refused(work, commands)
        replaced(work, commands)
        beside(work)
        edited(work)
        bundle(work)
    if failures:
        sys.exit(f"{len(failures)} failed")


main()
