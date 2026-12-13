#!/usr/bin/env python3
"""Print a runner pin only after authenticating a detached NMOD signature."""

import argparse
import hashlib
from pathlib import Path
import subprocess


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("--public-key", required=True, type=Path,
                        help="independently trusted publisher public key in PEM format")
    parser.add_argument("--signature", required=True, type=Path,
                        help="binary detached signature produced by openssl dgst -sha256 -sign")
    parser.add_argument("archive", type=Path)
    args = parser.parse_args()
    try:
        # NMOD 1, src/runner/module_archive.hpp. Verify and hash one snapshot,
        # not two reads of a path that might change between the two operations.
        limit = 64 << 20
        with args.archive.open("rb") as source:
            data = source.read(limit + 1)
        if len(data) > limit or not data.startswith(b"NMOD0001"):
            parser.error("expected an NMOD 1 archive of at most 64 MiB")
        verified = subprocess.run(["openssl", "dgst", "-sha256", "-verify", str(args.public_key.absolute()),
                                   "-signature", str(args.signature.absolute())],
                                  input=data, stdout=subprocess.DEVNULL)
    except OSError as error:
        parser.error(str(error))
    if verified.returncode != 0:
        parser.error("publisher signature verification failed")
    print(hashlib.sha256(data).hexdigest())


if __name__ == "__main__":
    main()
