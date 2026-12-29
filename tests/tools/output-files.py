#!/usr/bin/env python3
"""What `-o` does to a file that already exists: a special file is written into, a regular one replaced whole."""
import fcntl
import os
import pathlib
import resource
import signal
import socket
import stat
import subprocess
import sys
import tempfile
import threading
import time
import tty
import unittest

NEURA = pathlib.Path(sys.argv.pop(1)).resolve()

PROGRAM = """import Std.Io.Console as console;
import Std.Program as program;

export let App = module : program.Entry (
    export let main = func(args: string[]) -> program.ExitCode {
        console.println("hello");
        return program.ExitCode.Ok;
    };
);
"""


class OutputFiles(unittest.TestCase):
    @classmethod
    def setUpClass(cls):
        cls.temporary = tempfile.TemporaryDirectory()
        cls.addClassCleanup(cls.temporary.cleanup)
        cls.root = pathlib.Path(cls.temporary.name)
        cls.source = cls.root / "app.nra"
        cls.source.write_text(PROGRAM)
        cls.image = cls.root / "app.nvr"
        subprocess.run([NEURA, "build", cls.source, "-o", cls.image], check=True, capture_output=True)
        cls.commands = {
            "build": ["build", cls.source],
            "build --native": ["build", "--native", cls.source],
            "emit-ir": ["emit-ir", cls.source],
            "disassemble": ["disassemble", cls.image],
        }

    def setUp(self):
        directory = tempfile.TemporaryDirectory(dir=self.root)
        self.addCleanup(directory.cleanup)
        self.directory = pathlib.Path(directory.name)

    def neura(self, arguments, target, **options):
        return subprocess.run([NEURA, *arguments, "-o", target], capture_output=True, timeout=120, **options)

    def expected(self, arguments):
        target = self.directory / "regular"
        self.assertEqual(self.neura(arguments, target).returncode, 0)
        data = target.read_bytes()
        target.unlink()
        return data

    def read_while(self, descriptor, size, action):
        """Runs `action` while a thread reads `size` bytes from `descriptor`."""
        data = bytearray()

        def reader():
            while len(data) < size:
                try:
                    piece = os.read(descriptor, 65536)
                except BlockingIOError:
                    continue
                if not piece:
                    return
                data.extend(piece)

        thread = threading.Thread(target=reader, daemon=True)
        thread.start()
        result = action()
        thread.join(30 if result.returncode == 0 else 0)
        return result, bytes(data)

    def test_a_fifo_is_written_into(self):
        for name, arguments in self.commands.items():
            with self.subTest(name):
                expected = self.expected(arguments)
                target = self.directory / "fifo"
                os.mkfifo(target)
                before = target.lstat()
                # The writer's end kept open here keeps the reader from an early end of file.
                descriptor = os.open(target, os.O_RDWR)
                try:
                    result, data = self.read_while(descriptor, len(expected), lambda: self.neura(arguments, target))
                finally:
                    os.close(descriptor)
                after = target.lstat()
                self.assertEqual(result.returncode, 0, result.stderr)
                self.assertEqual((after.st_ino, after.st_mode), (before.st_ino, before.st_mode))
                self.assertTrue(stat.S_ISFIFO(after.st_mode))
                self.assertEqual(data, expected)
                self.assertEqual([entry.name for entry in self.directory.iterdir()], ["fifo"])
                target.unlink()

    def test_a_character_device_is_written_into(self):
        # A terminal, not /dev/null: a broken build run as root would replace that for the whole machine.
        master, slave = os.openpty()
        try:
            tty.setraw(slave)
            target = os.ttyname(slave)
            before = os.lstat(target)
            expected = self.expected(self.commands["build"])
            result, data = self.read_while(master, len(expected), lambda: self.neura(self.commands["build"], target))
            after = os.lstat(target)
        finally:
            os.close(master)
            os.close(slave)
        self.assertEqual(result.returncode, 0, result.stderr)
        self.assertEqual((after.st_ino, after.st_mode, after.st_rdev), (before.st_ino, before.st_mode, before.st_rdev))
        self.assertEqual(data, expected)

    def test_a_socket_is_refused_and_stays(self):
        target = self.directory / "socket"
        with socket.socket(socket.AF_UNIX) as listener:
            listener.bind(str(target))
            result = self.neura(self.commands["build"], target)
            self.assertNotEqual(result.returncode, 0)
            self.assertIn(b"cannot write", result.stderr)
            self.assertTrue(stat.S_ISSOCK(target.lstat().st_mode))

    @unittest.skipUnless(os.path.isdir("/proc/self/fd"), "descriptors are named by links only on Linux")
    def test_a_named_descriptor_is_written_into(self):
        link = self.directory / "own"
        link.symlink_to("/proc/self/fd/1")
        links = [link] + [name for name in ("/dev/stdout", "/dev/fd/1") if os.path.lexists(name)]
        if os.geteuid() == 0 and "/dev/stdout" in links:
            links.remove("/dev/stdout")  # A broken build could replace it for the whole machine; `own` reads the same.
        for name, arguments in self.commands.items():
            expected = self.expected(arguments)
            for target in links:
                with self.subTest(name, target=target):
                    before = os.lstat(target)
                    # /dev/fd/1 has another inode in each process, so compare the links that are files.
                    piped = self.neura(arguments, target)
                    self.assertEqual((piped.returncode, piped.stdout), (0, expected), piped.stderr)
                    file = self.directory / "redirected"
                    with open(file, "wb") as output:
                        output.write(b"before")
                        output.flush()
                        result = subprocess.run([NEURA, *arguments, "-o", target], stdout=output,
                                                stderr=subprocess.PIPE, timeout=120)
                        self.assertEqual(result.returncode, 0, result.stderr)
                        output.seek(0, os.SEEK_CUR)
                        os.write(output.fileno(), b"after")
                    self.assertEqual(file.read_bytes(), b"before" + expected + b"after")
                    if target != "/dev/fd/1":
                        self.assertEqual(os.lstat(target).st_ino, before.st_ino)
        self.assertEqual(sorted(entry.name for entry in self.directory.iterdir()), ["own", "redirected"])

    @unittest.skipUnless(os.path.isdir("/proc/self/fd"), "descriptors are named by links only on Linux")
    def test_a_closed_descriptor_is_an_error(self):
        link = self.directory / "own"
        link.symlink_to("/proc/self/fd/999")
        result = self.neura(self.commands["build"], link)
        self.assertNotEqual(result.returncode, 0)
        self.assertIn(b"cannot write", result.stderr)
        self.assertTrue(link.is_symlink())

    def test_a_link_to_a_regular_file_is_replaced_and_the_file_kept(self):
        file, target = self.directory / "file", self.directory / "link"
        for text in (str(file), "file", f"/proc/{os.getpid()}/fd/../../self/fd/1", "/proc/self/fd/1x"):
            with self.subTest(text):
                file.write_bytes(b"old")
                target.unlink(missing_ok=True)
                target.symlink_to(text)
                result = self.neura(self.commands["build"], target)
                self.assertEqual((result.returncode, result.stdout), (0, b""), result.stderr)
                self.assertTrue(stat.S_ISREG(target.lstat().st_mode))
                self.assertEqual(file.read_bytes(), b"old")

    def test_a_link_named_like_a_descriptor_is_replaced(self):
        file, target = self.directory / "file", self.directory / "1"
        file.write_bytes(b"old")
        target.symlink_to(file)
        for path, options in ((target, {}), ("1", {"cwd": self.directory})):
            with self.subTest(path):
                result = self.neura(self.commands["build"], path, **options)
                self.assertEqual((result.returncode, result.stdout), (0, b""), result.stderr)
                self.assertTrue(stat.S_ISREG(target.lstat().st_mode))
                self.assertEqual(file.read_bytes(), b"old")
                target.unlink()
                target.symlink_to(file)

    @unittest.skipUnless(os.path.isdir("/proc/self/fd"), "descriptors are named by links only on Linux")
    def test_a_full_pipe_that_does_not_block_is_waited_for(self):
        expected = self.expected(self.commands["build"])
        reader, writer = os.pipe()
        try:
            fcntl.fcntl(writer, getattr(fcntl, "F_SETPIPE_SZ", 1031), 4096)  # Less than the image.
            os.set_blocking(writer, False)
            with subprocess.Popen([NEURA, *self.commands["build"], "-o", "/dev/fd/1"], stdout=writer,
                                  stderr=subprocess.PIPE) as process:
                os.close(writer)
                writer = None
                data = bytearray()
                while piece := os.read(reader, 512):
                    data.extend(piece)
                    time.sleep(0.001)
                error = process.stderr.read()
                self.assertEqual(process.wait(60), 0, error)
        finally:
            os.close(reader)
            if writer is not None:
                os.close(writer)
        self.assertEqual(bytes(data), expected)

    def test_a_link_is_replaced_and_its_target_kept(self):
        fifo, target = self.directory / "fifo", self.directory / "link"
        os.mkfifo(fifo)
        target.symlink_to(fifo)
        self.assertEqual(self.neura(self.commands["build"], target).returncode, 0)
        self.assertTrue(stat.S_ISREG(target.lstat().st_mode))
        self.assertTrue(stat.S_ISFIFO(fifo.lstat().st_mode))

    def test_a_regular_file_is_replaced_whole(self):
        target = self.directory / "app.nvr"
        target.write_bytes(b"old")
        old = target.stat().st_ino
        with open(target, "rb") as open_before:
            self.assertEqual(self.neura(self.commands["build"], target).returncode, 0)
            self.assertEqual(open_before.read(), b"old")
        self.assertNotEqual(target.stat().st_ino, old)
        self.assertEqual(target.read_bytes(), self.image.read_bytes())

    def test_a_write_that_fails_half_way_keeps_the_regular_file(self):
        target = self.directory / "app.nvr"
        target.write_bytes(b"old")

        def limit():
            signal.signal(signal.SIGXFSZ, signal.SIG_IGN)
            resource.setrlimit(resource.RLIMIT_FSIZE, (4096, 4096))

        self.assertGreater(self.image.stat().st_size, 4096)
        result = self.neura(self.commands["build"], target, preexec_fn=limit)
        self.assertNotEqual(result.returncode, 0)
        self.assertIn(b"writing", result.stderr)
        self.assertEqual(target.read_bytes(), b"old")
        self.assertEqual([entry.name for entry in self.directory.iterdir()], ["app.nvr"])


if __name__ == "__main__":
    unittest.main()
