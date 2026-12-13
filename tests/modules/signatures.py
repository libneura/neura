"""Check offline publisher pin provisioning with the OpenSSL CLI."""

import hashlib
from pathlib import Path
import subprocess
import sys
import tempfile


helper = Path(__file__).resolve().parents[2] / "scripts/verify-module.py"
with tempfile.TemporaryDirectory() as tmp:
    root = Path(tmp)

    def openssl(*args):
        subprocess.run(["openssl", *args], cwd=root, capture_output=True, check=True, timeout=30)

    # This exercises signature provisioning, not archive decoding or execution.
    data = b"NMOD0001\x00signature fixture"
    (root / "provider.nmod").write_bytes(data)
    for name in ("publisher", "other"):
        openssl("genpkey", "-algorithm", "EC", "-pkeyopt", "ec_paramgen_curve:P-256", "-out", name + ".pem")
        openssl("pkey", "-in", name + ".pem", "-pubout", "-out", name + ".pub")
    openssl("dgst", "-sha256", "-sign", "publisher.pem", "-out", "provider.sig", "provider.nmod")
    for key, signature, accept in (("publisher.pub", "provider.sig", True),
                                   ("other.pub", "provider.sig", False),
                                   ("publisher.pub", "missing.sig", False)):
        result = subprocess.run([sys.executable, helper, "--public-key", key, "--signature", signature,
                                 "provider.nmod"], cwd=root, capture_output=True, text=True, timeout=30)
        assert (result.returncode == 0) == accept, result
        assert result.stdout == (hashlib.sha256(data).hexdigest() + "\n" if accept else ""), result
