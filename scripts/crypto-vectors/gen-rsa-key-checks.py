#!/usr/bin/env python3
"""Consistent and inconsistent RSA private keys for Std.Crypto.Asymmetric.Rsa.parse_private_key, and a signature
under a key whose public exponent is given with leading zero bytes.

Primes come from a seeded generator and a Miller-Rabin test, so the output is the same on every run. Each valid
key is loaded by `cryptography` before it is written. Tables:
- keys: n, e, d, p, q and dP, dQ, qInv ("-" to have them computed), and the expected outcome: "ok", or
  "invalid" for `crypto.invalid_key`.
- padded: n, e with 4,000 leading zero bytes, a message and its PKCS #1 v1.5 SHA-256 signature.

    python3 scripts/crypto-vectors/gen-rsa-key-checks.py
"""
import random

import cryptography
from cryptography.hazmat.primitives import hashes
from cryptography.hazmat.primitives.asymmetric import padding, rsa

from nra_vectors import pattern, write_module

R = random.Random(20261209)
SMALL = (2, 3, 5, 7, 11, 13, 17, 19, 23, 29, 31, 37)


def is_prime(n: int) -> bool:
    if n < 2:
        return False
    for p in SMALL:
        if n % p == 0:
            return n == p
    d, r = n - 1, 0
    while d % 2 == 0:
        d //= 2
        r += 1
    for a in SMALL:
        x = pow(a, d, n)
        if x in (1, n - 1):
            continue
        for _ in range(r - 1):
            x = x * x % n
            if x == n - 1:
                break
        else:
            return False
    return True


def prime(bits: int) -> int:
    while True:
        v = R.getrandbits(bits) | (3 << (bits - 2)) | 1
        if v % 65537 != 1 and is_prime(v):
            return v


def key(p_bits: int, q_bits: int, n_bits: int) -> tuple[int, int, int, int]:
    while True:
        p, q = prime(p_bits), prime(q_bits)
        if (p * q).bit_length() == n_bits:
            return p * q, pow(65537, -1, (p - 1) * (q - 1)), p, q


def hx(value: int, pad: int = 0) -> str:
    return "00" * pad + format(value, "x").zfill(max(2, (value.bit_length() + 7) // 8 * 2))


def checked(n: int, d: int, p: int, q: int) -> None:
    rsa.RSAPrivateNumbers(p, q, d, d % (p - 1), d % (q - 1), pow(q, -1, p),
                          rsa.RSAPublicNumbers(65537, n)).private_key()


def key_rows() -> list[list[str]]:
    n, d, p, q = key(1024, 1024, 2048)
    checked(n, d, p, q)
    dp, dq, qi = d % (p - 1), d % (q - 1), pow(q, -1, p)
    e = hx(65537)
    rows = [
        ["balanced", hx(n), e, hx(d), hx(p), hx(q), "-", "-", "-", "ok"],
        ["balanced with CRT values", hx(n), e, hx(d), hx(p), hx(q), hx(dp), hx(dq), hx(qi), "ok"],
        ["p with 200 leading zero bytes", hx(n), e, hx(d), hx(p, 200), hx(q), "-", "-", "-", "ok"],
        ["p = n and q = 1", hx(n), e, hx(d), hx(n), "01", "-", "-", "-", "invalid"],
        ["q = n and p = 1, CRT values", hx(n), e, hx(d), "01", hx(n), hx(dp), hx(dq), hx(qi), "invalid"],
        ["d wider than n", hx(n), e, hx(d + (1 << 2100)), hx(p), hx(q), "-", "-", "-", "invalid"],
        ["d wider than n, CRT values", hx(n), e, hx(d + (1 << 2100)), hx(p), hx(q), hx(dp), hx(dq), hx(qi),
         "invalid"],
        ["d plus n", hx(n), e, hx(d + n), hx(p), hx(q), "-", "-", "-", "invalid"],
        ["d zero, CRT values", hx(n), e, "00", hx(p), hx(q), hx(dp), hx(dq), hx(qi), "invalid"],
        ["dP plus p - 1", hx(n), e, hx(d), hx(p), hx(q), hx(dp + p - 1), hx(dq), hx(qi), "invalid"],
        ["dQ of another d", hx(n), e, hx(d), hx(p), hx(q), hx(dp), hx((dq + 2) % (q - 1)), hx(qi), "invalid"],
        ["dP wider than n", hx(n), e, hx(d), hx(p), hx(q), hx(dp + (1 << 1200)), hx(dq), hx(qi), "invalid"],
        ["qInv plus p", hx(n), e, hx(d), hx(p), hx(q), hx(dp), hx(dq), hx(qi + p), "invalid"],
    ]
    # n = p^2: p q = n holds, but the factors are equal.
    sq = p * p
    d_sq = pow(65537, -1, p * (p - 1))
    rows.append(["p = q", hx(sq), e, hx(d_sq), hx(p), hx(p), "-", "-", "-", "invalid"])
    # A valid key whose primes do not fit half the modulus length.
    n, d, p, q = key(600, 1448, 2048)
    checked(n, d, p, q)
    rows.append(["primes of 600 and 1448 bits", hx(n), e, hx(d), hx(p), hx(q), "-", "-", "-", "invalid"])
    rows.append(["primes of 600 and 1448 bits, CRT values", hx(n), e, hx(d), hx(p), hx(q), hx(d % (p - 1)),
                 hx(d % (q - 1)), hx(pow(q, -1, p)), "invalid"])
    return rows


def padded_rows() -> list[list[str]]:
    n, d, p, q = key(1024, 1024, 2048)
    private = rsa.RSAPrivateNumbers(p, q, d, d % (p - 1), d % (q - 1), pow(q, -1, p),
                                    rsa.RSAPublicNumbers(65537, n)).private_key()
    message = pattern(32)
    signature = private.sign(message, padding.PKCS1v15(), hashes.SHA256())
    return [[hx(n), hx(65537, 4000), message.hex(), signature.hex()]]


def main() -> None:
    write_module("crypto-asymmetric", "rsa-key-vectors.nra", "RsaKeyVectors", [
        "python3 scripts/crypto-vectors/gen-rsa-key-checks.py",
        "Seeded primes; valid keys and the signature checked with cryptography " + cryptography.__version__ + ".",
    ], [
        ("keys", ["case", "n", "e", "d", "p", "q", "dP", "dQ", "qInv", "outcome"], key_rows()),
        ("padded", ["n", "e", "message", "signature"], padded_rows()),
    ])


if __name__ == "__main__":
    main()
