#!/usr/bin/env python3
"""Hostile and boundary inputs for Std.Crypto.Pki path validation, OCSP and certificate parsing.

Every certificate and response is DER written here byte by byte, so that fields that `cryptography` refuses to
emit (RSA exponents of 34 bits, GeneralizedTime before 2050, critical singleExtensions) can be built. Keys are
derived from fixed labels and signatures are Ed25519 (deterministic), so the output is the same on every run.
Signatures that no test checks (pool candidates whose keys are random RSA moduli) are fixed filler bytes. Each
OCSP response and each correctly signed certificate is checked with `cryptography` 43 before it is written.

Tables:
- budget: a leaf whose issuer name matches pool candidates that carry costly RSA keys, structurally unusable
  candidates, and a set of self-issued certificates that all could issue each other.
- exponents: RSA keys at and past the 33-bit public exponent bound.
- policy: a chain whose policy mappings would expand the policy tree far past its caps.
- validity: certificates whose validity dates use the wrong or the right time type (RFC 5280, 4.1.2.5).
- ocsp: responses with critical and non-critical extensions, and without nextUpdate at several ages.

    python3 scripts/crypto-vectors/gen-pki-hostile.py
"""

import datetime
import hashlib

import cryptography
from cryptography.hazmat.primitives.asymmetric.ed25519 import Ed25519PrivateKey

from nra_vectors import write_module

NOW = 1780000000  # 2026-05-28T20:26:40Z, the validation time of the tests.


def tlv(tag: int, content: bytes) -> bytes:
    n = len(content)
    if n < 128:
        length = bytes([n])
    else:
        raw = n.to_bytes((n.bit_length() + 7) // 8, "big")
        length = bytes([0x80 | len(raw)]) + raw
    return bytes([tag]) + length + content


def seq(*items: bytes) -> bytes:
    return tlv(0x30, b"".join(items))


def oid(dotted: str) -> bytes:
    parts = [int(x) for x in dotted.split(".")]
    out = b""
    for value in [parts[0] * 40 + parts[1]] + parts[2:]:
        groups = [value & 0x7F]
        value >>= 7
        while value:
            groups.append(0x80 | (value & 0x7F))
            value >>= 7
        out += bytes(reversed(groups))
    return tlv(6, out)


def integer(value: int) -> bytes:
    return tlv(2, value.to_bytes(value.bit_length() // 8 + 1, "big"))


def bit_string(data: bytes) -> bytes:
    return tlv(3, b"\0" + data)


def explicit(number: int, content: bytes) -> bytes:
    return tlv(0xA0 | number, content)


def name(cn: str) -> bytes:
    return seq(tlv(0x31, seq(oid("2.5.4.3"), tlv(0x13, cn.encode()))))


def utc(epoch: int) -> bytes:
    return tlv(0x17, datetime.datetime.fromtimestamp(epoch, datetime.timezone.utc).strftime("%y%m%d%H%M%SZ").encode())


def generalized(epoch: int) -> bytes:
    return tlv(0x18, datetime.datetime.fromtimestamp(epoch, datetime.timezone.utc).strftime("%Y%m%d%H%M%SZ").encode())


def stamp(epoch: int) -> bytes:
    """The time type RFC 5280, 4.1.2.5 requires: UTCTime through 2049, GeneralizedTime from 2050."""
    return utc(epoch) if epoch < 2524608000 else generalized(epoch)


def stream(label: str, length: int) -> bytes:
    out = b""
    counter = 0
    while len(out) < length:
        out += hashlib.sha256(label.encode() + counter.to_bytes(4, "big")).digest()
        counter += 1
    return out[:length]


def ed_key(label: str) -> Ed25519PrivateKey:
    return Ed25519PrivateKey.from_private_bytes(hashlib.sha256(label.encode()).digest())


def ed_spki(key: Ed25519PrivateKey) -> bytes:
    return seq(seq(oid("1.3.101.112")), bit_string(key.public_key().public_bytes_raw()))


def rsa_spki(bits: int, exponent: int, label: str) -> bytes:
    raw = bytearray(stream(label, bits // 8))
    raw[0] |= 0x80
    raw[-1] |= 1
    modulus = int.from_bytes(raw, "big")
    return seq(seq(oid("1.2.840.113549.1.1.1"), tlv(5, b"")), bit_string(seq(integer(modulus), integer(exponent))))


def extension(dotted: str, critical: bool, value: bytes) -> bytes:
    return seq(oid(dotted), tlv(1, b"\xff") if critical else b"", tlv(4, value))


def ca_extensions(ski: bytes, aki: bytes = b"") -> list:
    exts = [extension("2.5.29.19", True, seq(tlv(1, b"\xff"))),
            extension("2.5.29.15", True, tlv(3, b"\x01\x06")),
            extension("2.5.29.14", False, tlv(4, ski))]
    if aki:
        exts.append(extension("2.5.29.35", False, seq(tlv(0x80, aki))))
    return exts


ED25519 = seq(oid("1.3.101.112"))
RSA_SHA256 = seq(oid("1.2.840.113549.1.1.11"), tlv(5, b""))


def certificate(serial: int, issuer: str, subject: str, spki: bytes, extensions: list, signer=None,
                algorithm: bytes = ED25519, not_before: bytes = None, not_after: bytes = None) -> bytes:
    validity = seq(not_before or utc(1577836800), not_after or utc(2208988800))  # 2020-01-01 to 2040-01-01
    tbs = seq(explicit(0, integer(2)), integer(serial), algorithm, name(issuer), validity, name(subject), spki,
              explicit(3, seq(*extensions)) if extensions else b"")
    if signer is not None:
        signature = signer.sign(tbs)
        signer.public_key().verify(signature, tbs)
    else:
        signature = stream("filler signature %d" % serial, 256)
    return seq(tbs, algorithm, bit_string(signature))


def key_id(label: str) -> bytes:
    return hashlib.sha256(label.encode()).digest()[:20]


def budget_rows() -> list:
    root = ed_key("hostile root")
    rows = [["root", certificate(1, "Root", "Root", ed_spki(root), ca_extensions(key_id("root")), root)]]
    # The leaf names "Evil" as its issuer, carries no authorityKeyIdentifier and claims an RSA signature, so every
    # candidate below that is named "Evil" is tried under its own key.
    leaf_key = ed_key("hostile leaf")
    rows.append(["leaf", certificate(2, "Evil", "leaf", ed_spki(leaf_key), [], None, RSA_SHA256)])

    def candidate(kind: str, serial: int, spki: bytes, exts: list, not_after: bytes = None):
        rows.append([kind, certificate(serial, "Root", "Evil", spki, exts, None, RSA_SHA256, None, not_after)])

    e33 = (1 << 33) - 1
    for i in range(4):
        candidate("rsa8192", 100 + i, rsa_spki(8192, e33, "rsa8192 %d" % i), ca_extensions(key_id("8192 %d" % i)))
    for i in range(2):
        candidate("rsa16384", 200 + i, rsa_spki(16384, e33, "rsa16384 %d" % i), ca_extensions(key_id("16384 %d" % i)))
    for i in range(40):
        candidate("rsa2048", 300 + i, rsa_spki(2048, e33, "rsa2048 %d" % i), ca_extensions(key_id("2048 %d" % i)))
    small = rsa_spki(2048, 65537, "rsa2048 e65537")
    candidate("expired", 400, small, ca_extensions(key_id("expired")), utc(1600000000))
    candidate("not-ca", 401, small, [extension("2.5.29.14", False, tlv(4, key_id("not-ca")))])
    candidate("no-key-cert-sign", 402, small, [extension("2.5.29.19", True, seq(tlv(1, b"\xff"))),
                                                extension("2.5.29.15", True, tlv(3, b"\x07\x80")),
                                                extension("2.5.29.14", False, tlv(4, key_id("no-kcs")))])
    # Six self-issued CA certificates named "Loop" with distinct keys: each could issue every other, so without a
    # bound depth-first building would try their 1,956 orderings.
    for i in range(6):
        key = ed_key("loop %d" % i)
        rows.append(["loop", certificate(500 + i, "Loop", "Loop", ed_spki(key), ca_extensions(key_id("loop %d" % i)),
                                         None, ED25519)])
    rows.append(["loop-leaf", certificate(510, "Loop", "loop leaf", ed_spki(leaf_key), [], None, ED25519)])
    return [[kind, der.hex()] for kind, der in rows]


def exponent_rows() -> list:
    rows = []
    for bits_of_e in (17, 33, 34, 64):
        exponent = (1 << (bits_of_e - 1)) | 1 if bits_of_e > 17 else 65537
        spki = rsa_spki(2048, exponent, "exponent key")
        cert = certificate(600 + bits_of_e, "Root", "Exponent", spki, [], None, RSA_SHA256)
        modulus = bytearray(stream("exponent key", 256))
        modulus[0] |= 0x80
        modulus[-1] |= 1
        rows.append([str(bits_of_e), cert.hex(), bytes(modulus).hex(),
                     exponent.to_bytes((exponent.bit_length() + 7) // 8, "big").hex()])
    return rows


def policy_rows(count_x: int, count_m: int) -> list:
    """RFC 5280 policy chain Root -> I1 -> I2 -> I3 -> leaf: I1 asserts X policies and maps each to P, I2 asserts P
    and maps it to M policies, I3 and the leaf assert anyPolicy. Processing I3 would add X * M nodes."""
    keys = {n: ed_key("policy " + n) for n in ["root", "i1", "i2", "i3", "leaf"]}

    def policies(dotted):
        return extension("2.5.29.32", False, seq(*[seq(oid(d)) for d in dotted]))

    def mappings(pairs):
        return extension("2.5.29.33", True, seq(*[seq(oid(a), oid(b)) for a, b in pairs]))

    p = "1.3.6.1.4.1.99999.1"
    xs = ["1.3.6.1.4.1.99999.2.%d" % j for j in range(count_x)]
    qs = ["1.3.6.1.4.1.99999.3.%d" % j for j in range(count_m)]
    any_policy = "2.5.29.32.0"
    chain = [
        ("root", "Root", "Root", []),
        ("i1", "Root", "I1", [policies(xs), mappings([(x, p) for x in xs])]),
        ("i2", "I1", "I2", [policies([p]), mappings([(p, q) for q in qs])]),
        ("i3", "I2", "I3", [policies([any_policy])]),
    ]
    rows = []
    for n, issuer, subject, extra in chain:
        signer = keys["root" if issuer == "Root" else issuer.lower()]
        aki = b"" if n == "root" else key_id("policy " + ("root" if issuer == "Root" else issuer.lower()))
        der = certificate(700 + len(rows), issuer, subject, ed_spki(keys[n]), ca_extensions(key_id("policy " + n), aki)
                          + extra, signer)
        rows.append([n, der.hex()])
    san = extension("2.5.29.17", False, seq(tlv(0x82, b"example.com")))
    leaf = certificate(710, "I3", "leaf", ed_spki(keys["leaf"]),
                       [san, policies([any_policy]), extension("2.5.29.35", False, seq(tlv(0x80, key_id("policy i3"))))],
                       keys["i3"])
    rows.append(["leaf", leaf.hex()])
    return rows


def validity_rows() -> list:
    """(case, DER, "valid" or the refusal): certificates signed by the hostile root."""
    root = ed_key("hostile root")
    key = ed_key("validity leaf")
    y2049 = 2524607999  # 2049-12-31T23:59:59Z
    y2050 = 2524608000  # 2050-01-01T00:00:00Z
    cases = [
        ("both UTCTime", utc(1577836800), utc(y2049), "valid"),
        ("notAfter 2050 as GeneralizedTime", utc(1577836800), generalized(y2050), "valid"),
        ("notBefore 2020 as GeneralizedTime", generalized(1577836800), utc(y2049), "refused"),
        ("notAfter 2049 as GeneralizedTime", utc(1577836800), generalized(y2049), "refused"),
    ]
    rows = []
    for i, (case, before, after, verdict) in enumerate(cases):
        der = certificate(800 + i, "Root", "Validity %d" % i, ed_spki(key), [], root, ED25519, before, after)
        rows.append([case, der.hex(), verdict])
    return rows


def ocsp_rows() -> list:
    """(case, response DER, expected code or "good"), for the leaf at NOW with no skew and the default maximum age."""
    ca = ed_key("ocsp ca")
    ca_der = certificate(900, "OCSP CA", "OCSP CA", ed_spki(ca), ca_extensions(key_id("ocsp ca")), ca)
    leaf_der = certificate(0x1234, "OCSP CA", "OCSP leaf", ed_spki(ed_key("ocsp leaf")), [], ca)
    cert_id = seq(seq(oid("2.16.840.1.101.3.4.2.1"), tlv(5, b"")), tlv(4, hashlib.sha256(name("OCSP CA")).digest()),
                  tlv(4, hashlib.sha256(ca.public_key().public_bytes_raw()).digest()), integer(0x1234))
    unknown = "1.3.6.1.4.1.99999.77"
    nonce = "1.3.6.1.5.5.7.48.1.2"

    def response(this_update: int, next_update, single_exts: list, response_exts: list) -> bytes:
        single = cert_id + tlv(0x80, b"") + generalized(this_update)
        if next_update is not None:
            single += explicit(0, generalized(next_update))
        if single_exts:
            single += explicit(1, seq(*single_exts))
        data = explicit(1, name("OCSP CA")) + generalized(this_update) + seq(seq(single))
        if response_exts:
            data += explicit(1, seq(*response_exts))
        tbs = seq(data)
        signature = ca.sign(tbs)
        ca.public_key().verify(signature, tbs)
        basic = seq(tbs, ED25519, bit_string(signature))
        return seq(tlv(0x0A, b"\0"), explicit(0, seq(oid("1.3.6.1.5.5.7.48.1.1"), tlv(4, basic))))

    day = 86400
    t = NOW - day
    stale = "ocsp.stale"
    critical = "ocsp.unknown_critical_extension"
    cases = [
        ("plain", response(t, NOW + day, [], []), "good"),
        ("unknown non-critical response extension", response(t, NOW + day, [], [extension(unknown, False, tlv(5, b""))]), "good"),
        ("unknown critical response extension", response(t, NOW + day, [], [extension(unknown, True, tlv(5, b""))]), critical),
        ("critical nonce", response(t, NOW + day, [], [extension(nonce, True, tlv(4, b"\x01" * 16))]), "good"),
        ("unknown non-critical single extension", response(t, NOW + day, [extension(unknown, False, tlv(5, b""))], []), "good"),
        ("unknown critical single extension", response(t, NOW + day, [extension(unknown, True, tlv(5, b""))], []), critical),
        ("critical CRL reference single extension",
         response(t, NOW + day, [extension("1.3.6.1.5.5.7.48.1.3", True, seq(explicit(1, tlv(2, b"\x05"))))], []), critical),
        ("no nextUpdate, one day old", response(t, None, [], []), "good"),
        ("no nextUpdate, exactly seven days old", response(NOW - 7 * day, None, [], []), "good"),
        ("no nextUpdate, seven days and a second old", response(NOW - 7 * day - 1, None, [], []), stale),
        ("no nextUpdate, ten years old", response(NOW - 3650 * day, None, [], []), stale),
        ("nextUpdate given, ten years after thisUpdate", response(NOW - 3650 * day, NOW + day, [], []), "good"),
    ]
    rows = [["issuer", ca_der.hex(), ""], ["certificate", leaf_der.hex(), ""]]
    rows += [[case, der.hex(), expected] for case, der, expected in cases]
    # A singleExtensions field that is not a SEQUENCE of Extension: an INTEGER inside [1].
    single = cert_id + tlv(0x80, b"") + generalized(t) + explicit(1, tlv(2, b"\x01"))
    tbs = seq(explicit(1, name("OCSP CA")) + generalized(t) + seq(seq(single)))
    basic = seq(tbs, ED25519, bit_string(ca.sign(tbs)))
    malformed = seq(tlv(0x0A, b"\0"), explicit(0, seq(oid("1.3.6.1.5.5.7.48.1.1"), tlv(4, basic))))
    rows.append(["malformed single extensions", malformed.hex(), "parse"])
    return rows


def main() -> None:
    write_module("crypto-pki", "hostile-vectors.nra", "HostileVectors", [
        "python3 scripts/crypto-vectors/gen-pki-hostile.py",
        "DER written by the script; Ed25519 signatures and checks with cryptography " + cryptography.__version__ + ".",
        "Validation time 1780000000 (2026-05-28T20:26:40Z).",
    ], [
        ("budget", ["kind", "certificate"], budget_rows()),
        ("exponents", ["exponent bits", "certificate", "modulus", "exponent"], exponent_rows()),
        ("policy", ["name", "certificate"], policy_rows(100, 200)),
        ("validity", ["case", "certificate", "expected"], validity_rows()),
        ("ocsp", ["case", "DER", "expected code"], ocsp_rows()),
    ])


if __name__ == "__main__":
    main()
