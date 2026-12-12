"""Certificates and CRLs for the revocation tests, made with openssl in a temporary directory.

`make(openssl, root)` returns the paths by name:

- `ca`: a root CA (keyUsage keyCertSign and cRLSign); `other_ca`: a second root that has no CRL.
- `server`/`server_key` (localhost, 127.0.0.1) and `revoked_server`/`revoked_server_key`, both issued by `ca`;
  `other_server`/`other_server_key`, issued by `other_ca`.
- `client`/`client_key` and `revoked_client`/`revoked_client_key` (clientAuth), issued by `ca`.
- Trust bundles: `ca_crl` (`ca` and a current CRL that revokes `revoked_server` and `revoked_client`),
  `both_crl` (`ca_crl` and `other_ca`, whose issuer has no CRL), `ca_expired_crl` (`ca` and a CRL whose
  nextUpdate has passed) and `ca_forged_crl` (`ca` and a CRL with `ca`'s name signed by another key).

Nothing is committed, so nothing expires in the repository.
"""
import pathlib
import subprocess


def _run(arguments, cwd):
    completed = subprocess.run([str(part) for part in arguments], cwd=cwd, stdout=subprocess.DEVNULL,
                               stderr=subprocess.PIPE, text=True)
    if completed.returncode != 0:
        raise RuntimeError(f"{arguments[1]} failed: {completed.stderr}")


def _authority(openssl, directory, name):
    """A root CA with its own `openssl ca` database in `directory`."""
    directory.mkdir()
    (directory / "index.txt").write_text("")
    (directory / "crlnumber").write_text("01\n")
    (directory / "ca.cnf").write_text(f"""[ ca ]
default_ca = authority
[ authority ]
dir = {directory.as_posix()}
database = $dir/index.txt
crlnumber = $dir/crlnumber
certificate = $dir/ca.pem
private_key = $dir/ca.key
new_certs_dir = $dir
serial = $dir/serial
default_md = sha256
default_days = 2
default_crl_days = 1
policy = anything
unique_subject = no
copy_extensions = copy
[ anything ]
commonName = supplied
[ req ]
distinguished_name = subject
[ subject ]
[ root ]
basicConstraints = critical, CA:true
keyUsage = critical, keyCertSign, cRLSign
subjectKeyIdentifier = hash
""")
    _run([openssl, "req", "-x509", "-newkey", "ec", "-pkeyopt", "ec_paramgen_curve:P-256", "-nodes", "-days", "2",
          "-subj", f"/CN={name}", "-config", directory / "ca.cnf", "-extensions", "root", "-keyout",
          directory / "ca.key", "-out", directory / "ca.pem", "-set_serial", "1"], directory)
    (directory / "serial").write_text("10\n")
    return directory


def _issue(openssl, authority, out, name, extensions):
    key, request, certificate = out / f"{name}.key", out / f"{name}.csr", out / f"{name}.pem"
    _run([openssl, "req", "-newkey", "ec", "-pkeyopt", "ec_paramgen_curve:P-256", "-nodes", "-subj",
          f"/CN={name}", "-keyout", key, "-out", request] + extensions, out)
    _run([openssl, "ca", "-batch", "-config", authority / "ca.cnf", "-notext", "-in", request, "-out", certificate],
         out)
    return certificate, key


def _crl(openssl, authority, out, name, extra=()):
    path = out / f"{name}.crl.pem"
    _run([openssl, "ca", "-batch", "-config", authority / "ca.cnf", "-gencrl", "-out", path] + list(extra), out)
    return path


def _bundle(path, *parts):
    path.write_text("".join(pathlib.Path(part).read_text() for part in parts))
    return path


def make(openssl, root):
    root = pathlib.Path(root).resolve()
    root.mkdir(parents=True, exist_ok=True)
    ca = _authority(openssl, root / "root-ca", "Neura Revocation Root")
    other = _authority(openssl, root / "other-ca", "Neura Revocation Other Root")
    server_extensions = ["-addext", "subjectAltName=DNS:localhost,IP:127.0.0.1", "-addext",
                         "extendedKeyUsage=serverAuth"]
    client_extensions = ["-addext", "extendedKeyUsage=clientAuth"]
    paths = {"ca": ca / "ca.pem", "other_ca": other / "ca.pem"}
    paths["server"], paths["server_key"] = _issue(openssl, ca, root, "server", server_extensions)
    paths["revoked_server"], paths["revoked_server_key"] = _issue(openssl, ca, root, "revoked-server",
                                                                   server_extensions)
    paths["client"], paths["client_key"] = _issue(openssl, ca, root, "client", client_extensions)
    paths["revoked_client"], paths["revoked_client_key"] = _issue(openssl, ca, root, "revoked-client",
                                                                   client_extensions)
    paths["other_server"], paths["other_server_key"] = _issue(openssl, other, root, "other-server",
                                                               server_extensions)
    for revoked in ("revoked_server", "revoked_client"):
        _run([openssl, "ca", "-batch", "-config", ca / "ca.cnf", "-revoke", paths[revoked]], root)
    current = _crl(openssl, ca, root, "current")
    expired = _crl(openssl, ca, root, "expired", ["-crl_lastupdate", "20200101000000Z", "-crl_nextupdate",
                                                   "20200102000000Z"])
    # The same issuer name under another key: its signature does not verify with the CA's key.
    impostor = _authority(openssl, root / "impostor-ca", "Neura Revocation Root")
    forged = _crl(openssl, impostor, root, "forged")
    paths["ca_crl"] = _bundle(root / "ca-crl.pem", paths["ca"], current)
    paths["both_crl"] = _bundle(root / "both-crl.pem", paths["ca"], current, paths["other_ca"])
    paths["ca_expired_crl"] = _bundle(root / "ca-expired-crl.pem", paths["ca"], expired)
    paths["ca_forged_crl"] = _bundle(root / "ca-forged-crl.pem", paths["ca"], forged)
    return paths
