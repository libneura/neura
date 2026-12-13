"""Authenticate provider pins; optionally exercise the runner with real archives."""

import hashlib
from pathlib import Path
import subprocess
import sys
import tempfile


repo = Path(__file__).resolve().parents[2]
helper = repo / "scripts/verify-module.py"
neura = Path(sys.argv[1]).resolve() if len(sys.argv) > 1 else None


def command(*args):
    return subprocess.run(args, cwd=root, capture_output=True, check=True, timeout=90, text=True).stdout


def authenticate(archive):
    command("openssl", "dgst", "-sha256", "-sign", "publisher.pem", "-out", "provider.sig", archive)
    pin = hashlib.sha256((root / archive).read_bytes()).hexdigest()
    for key, signature, accept in (("publisher.pub", "provider.sig", True),
                                   ("other.pub", "provider.sig", False),
                                   ("publisher.pub", "missing.sig", False)):
        result = subprocess.run([sys.executable, helper, "--public-key", key, "--signature", signature, archive],
                                cwd=root, capture_output=True, text=True, timeout=30)
        assert (result.returncode == 0) == accept, result
        assert result.stdout == (pin + "\n" if accept else ""), result
    return pin


with tempfile.TemporaryDirectory() as tmp:
    root = Path(tmp)
    for name in ("publisher", "other"):
        command("openssl", "genpkey", "-algorithm", "EC", "-pkeyopt", "ec_paramgen_curve:P-256",
                "-out", name + ".pem")
        command("openssl", "pkey", "-in", name + ".pem", "-pubout", "-out", name + ".pub")
    if neura is None:
        # Offline signature provisioning only; no archive decoding or execution.
        (root / "provider.nmod").write_bytes(b"NMOD0001\x00signature fixture")
        authenticate("provider.nmod")
    else:
        previous = None
        for example, denied, expected in (("injection", "Open failed with 14\n", "4\n3\nfalse\n"),
                                          ("certified", "Rejected 14\n", "false true\n")):
            sources = repo / "examples/modules" / example
            archive = example + ".nmod"
            host = example + ".nvr"
            command(neura, "build", sources / "provider.nra", "-o", archive)
            command(neura, "build", sources / "host.nra", "-o", host)
            assert command(neura, "run", host, "--", archive) == denied
            pin = authenticate(archive)
            if previous is not None:
                assert command(neura, "run", "--trust-module-sha256", previous, host, "--", archive) == denied
            assert command(neura, "run", "--trust-module-sha256", pin, host, "--", archive) == expected
            previous = pin
