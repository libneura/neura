"""Runs curl for the server tests with its request in a configuration file.

The Windows runner's curl is a Cygwin (MSYS2) program, whose runtime rebuilds its arguments from the Windows
command line by rules of its own: it brace-expands an unquoted "%{http_code}", reads an argument that starts
with "@" as a file of more arguments, and with globbing off (MSYS=noglob) drops the quotes of a JSON body and
keeps their backslashes. A request given as a configuration file (`curl -q --config <file>`, the body in a file
beside it) leaves the command line holding one path, which the runtime does not rewrite. This module is imported
by the tests from the directory of the script CTest starts.
"""

import itertools
import subprocess
from pathlib import Path

CALLS = itertools.count()


def text(value):
    """A quoted value of a curl configuration file, with curl's own escapes."""
    return '"' + value.replace("\\", "\\\\").replace('"', '\\"').replace("\n", "\\n") + '"'


def run(curl, work, url, *options, method=None, body=None, cacert=None, write_out=None, timeout=30):
    """Runs curl on `url` and returns the finished process (output as bytes).

    `options` are curl long options without their dashes, for example "http2" or "http1.1". `body` (bytes) is
    sent as the request body, byte for byte. `write_out` is curl's -w format. The body goes to standard
    output, followed by the write-out text. `-q` comes first: no .curlrc of the machine takes part.
    """
    stem = Path(work) / f"curl-{next(CALLS)}"
    lines = ["silent", "show-error", f"max-time = {timeout}", 'output = "-"', f"url = {text(url)}", *options]
    if method is not None:
        lines.append(f"request = {text(method)}")
    if cacert is not None:
        lines.append(f"cacert = {text(Path(cacert).as_posix())}")
    if write_out is not None:
        lines.append(f"write-out = {text(write_out)}")
    if body is not None:
        stem.with_suffix(".body").write_bytes(body)
        lines.append(f"data-binary = {text('@' + stem.with_suffix('.body').as_posix())}")
    stem.with_suffix(".config").write_bytes("".join(line + "\n" for line in lines).encode())
    return subprocess.run([curl, "-q", "--config", stem.with_suffix(".config").as_posix()], capture_output=True,
                          timeout=timeout + 10)
