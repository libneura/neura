#!/usr/bin/env python3
"""Build Biscuit v3.0 fixtures from Eclipse Biscuit samples and cryptography 43.

The official sample authorizer source and expected allow/deny outcomes come
from samples/current/samples.json. Signature payload v1 and proof-mismatch
fixtures are generated with independent Python protobuf framing and Ed25519.

    python3 scripts/crypto-vectors/gen-token-biscuit.py [source-directory]
"""

import hashlib
import json
import pathlib
import sys

from cryptography.hazmat.primitives.asymmetric.ed25519 import Ed25519PrivateKey, Ed25519PublicKey

from nra_vectors import write_module

PIN = "b3d3fe2d744ea8ee964ab0eba96dbc8c9bde1639"
DEFAULT = pathlib.Path("/home/dev/neura-gate/030/crypto2/sources/token/biscuit")
SUPPORTED = {1, 7, 8, 10, 11, 12, 15, 16, 19, 20, 22, 23}
BAD_SIGNATURE = {2, 3, 4, 5, 6}
UNSUPPORTED = set()
INVALID_RULE = 18


def varint(number: int) -> bytes:
    encoded = bytearray()
    while number >= 128:
        encoded.append((number & 127) | 128)
        number >>= 7
    encoded.append(number)
    return bytes(encoded)


def scalar(field: int, value: int) -> bytes:
    return varint(field * 8) + varint(value)


def blob(field: int, value: bytes) -> bytes:
    return varint(field * 8 + 2) + varint(len(value)) + value


def fields(data: bytes) -> list[tuple[int, int | bytes]]:
    def read_varint(offset: int) -> tuple[int, int]:
        value = 0
        for shift in range(0, 70, 7):
            byte = data[offset]
            offset += 1
            value |= (byte & 127) << shift
            if byte < 128:
                return value, offset
        raise ValueError("overlong varint in official fixture")

    offset = 0
    result = []
    while offset < len(data):
        tag, offset = read_varint(offset)
        value, offset = read_varint(offset)
        if tag & 7 == 2:
            end = offset + value
            if end > len(data):
                raise ValueError("truncated bytes in official fixture")
            value = data[offset:end]
            offset = end
        elif tag & 7 != 0:
            raise ValueError("unexpected wire type in official fixture")
        result.append((tag // 8, value))
    return result


def verify_reference(data: bytes, root: bytes) -> None:
    envelope = fields(data)
    key = Ed25519PublicKey.from_public_bytes(root)
    previous = b""
    for _, encoded in (f for f in envelope if f[0] in {2, 3}):
        block = dict(fields(encoded))
        public = dict(fields(block[2]))
        if public[1] != 0:
            raise ValueError("unexpected key algorithm")
        if block.get(5, 0) == 0:
            signed = block[1] + bytes(4) + public[2]
        else:
            if block[5] != 1:
                raise ValueError("unexpected signature payload version")
            signed = tagged_payload(block[1], public[2], previous)
        key.verify(block[3], signed)
        key = Ed25519PublicKey.from_public_bytes(public[2])
        previous = block[3]
    proof = dict(fields(dict(envelope)[4]))
    if 1 in proof:
        if Ed25519PrivateKey.from_private_bytes(proof[1]).public_key().public_bytes_raw() != key.public_bytes_raw():
            raise ValueError("incorrect proof key")
    else:
        key.verify(proof[2], block[1] + bytes(4) + public[2] + previous)


def tagged_payload(data: bytes, public_key: bytes, previous: bytes) -> bytes:
    message = (b"\0BLOCK\0\0VERSION\0" + (1).to_bytes(4, "little") + b"\0PAYLOAD\0" + data
               + b"\0ALGORITHM\0" + bytes(4) + b"\0NEXTKEY\0" + public_key)
    if previous:
        message += b"\0PREVSIG\0" + previous
    return message


def v1_example(root_seed: bytes, authority: bytes) -> tuple[bytes, bytes]:
    """Give a later block a valid right fact absent from the authority."""
    root = Ed25519PrivateKey.from_private_bytes(root_seed)
    next_seed = hashlib.sha256(b"Neura Biscuit test next").digest()
    last_seed = hashlib.sha256(b"Neura Biscuit test last").digest()
    next_key = Ed25519PrivateKey.from_private_bytes(next_seed)
    next_public = next_key.public_key().public_bytes_raw()
    last_public = Ed25519PrivateKey.from_private_bytes(last_seed).public_key().public_bytes_raw()
    raw = dict(fields(authority))[1]
    sig0 = root.sign(tagged_payload(raw, next_public, b""))
    block0 = blob(1, raw) + blob(2, scalar(1, 0) + blob(2, next_public)) + blob(3, sig0) + scalar(5, 1)
    # Authority registered file1/file2. Append file3 and right("file3", "read").
    pred = scalar(1, 4) + blob(2, scalar(3, 1026)) + blob(2, scalar(3, 0))
    local = blob(1, b"file3") + scalar(3, 3) + blob(4, blob(1, pred))
    sig1 = next_key.sign(tagged_payload(local, last_public, sig0))
    block1 = blob(1, local) + blob(2, scalar(1, 0) + blob(2, last_public)) + blob(3, sig1) + scalar(5, 1)
    signed = blob(2, block0) + blob(3, block1)
    return signed + blob(4, blob(1, last_seed)), signed + blob(4, blob(1, bytes(32)))


def mint_append_seal(sources: pathlib.Path, root_seed: bytes, root_public: bytes) -> list[str]:
    root = Ed25519PrivateKey.from_private_bytes(root_seed)
    next_seed = hashlib.sha256(b"Neura Biscuit test next").digest()
    final_seed = hashlib.sha256(b"Neura Biscuit test last").digest()
    next_key = Ed25519PrivateKey.from_private_bytes(next_seed)
    final_key = Ed25519PrivateKey.from_private_bytes(final_seed)
    authority_token = (sources / "test001_basic.bc").read_bytes()
    authority_block = dict(fields(dict(fields(authority_token))[2]))[1]
    check_token = (sources / "test012_authority_caveats.bc").read_bytes()
    check_data = dict(fields(dict(fields(check_token))[2]))[1]
    # Use the official resource("file1") check bytes unchanged. The authority has already defined file1.
    attenuation = scalar(3, 3) + blob(6, dict(fields(check_data))[6])

    def record(data, signer, next_public, previous):
        signature = signer.sign(tagged_payload(data, next_public, previous))
        encoded = blob(1, data) + blob(2, scalar(1, 0) + blob(2, next_public)) + blob(3, signature) + scalar(5, 1)
        return encoded, signature

    next_public = next_key.public_key().public_bytes_raw()
    final_public = final_key.public_key().public_bytes_raw()
    block0, sig0 = record(authority_block, root, next_public, b"")
    minted = blob(2, block0) + blob(4, blob(1, next_seed))
    block1, sig1 = record(attenuation, next_key, final_public, sig0)
    prefix = blob(2, block0) + blob(3, block1)
    appended = prefix + blob(4, blob(1, final_seed))
    sealed = prefix + blob(4, blob(2, final_key.sign(attenuation + bytes(4) + final_public + sig1)))
    for token in (minted, appended, sealed):
        verify_reference(token, root_public)
    return [value.hex() for value in (root_seed, next_seed, final_seed, minted, appended, sealed)]


def forgeries(sources: pathlib.Path, root: bytes) -> list[list[str]]:
    """Tokens altered without the keys they need, each with the error code verification must give."""
    basic = fields((sources / "test001_basic.bc").read_bytes())
    authority = [v for f, v in basic if f == 2][0]
    blocks = [v for f, v in basic if f == 3]
    secret = dict(fields(dict(basic)[4]))[1]
    other = fields((sources / "test007_scoped_rules.bc").read_bytes())
    other_block = [v for f, v in other if f == 3][-1]
    other_proof = dict(other)[4]
    sealed = fields((sources / "test020_sealed.bc").read_bytes())
    signature = dict(fields(dict(sealed)[4]))[2]

    def token(chain: list[bytes], proof: bytes | None) -> bytes:
        out = blob(2, authority) + b"".join(blob(3, b) for b in chain)
        return out + (blob(4, proof) if proof is not None else b"")

    def resealed(proof: bytes) -> bytes:
        return b"".join(blob(f, v) for f, v in sealed if f != 4) + blob(4, proof)

    rows = [
        ("last block dropped, proof kept", token(blocks[:-1], blob(1, secret)), "biscuit.proof"),
        ("proof secret with one bit changed", token(blocks, blob(1, secret[:-1] + bytes([secret[-1] ^ 1]))), "biscuit.proof"),
        ("proof secret truncated", token(blocks, blob(1, secret[:-1])), "biscuit.proof"),
        ("proof secret of another key", token(blocks, blob(1, hashlib.sha256(b"Neura Biscuit forged").digest())), "biscuit.proof"),
        ("proof secret given as a seal", token(blocks, blob(2, secret)), "biscuit.proof"),
        ("no proof", token(blocks, None), "biscuit.format"),
        ("block of another token in place of the last", token([other_block], other_proof), "biscuit.signature"),
        ("seal with one bit changed", resealed(blob(2, signature[:-1] + bytes([signature[-1] ^ 1]))), "biscuit.proof"),
        ("seal truncated", resealed(blob(2, signature[:-1])), "biscuit.proof"),
        ("seal given as a secret", resealed(blob(1, signature[:32])), "biscuit.proof"),
    ]
    for name, encoded, _ in rows:
        try:
            verify_reference(encoded, root)
        except Exception:  # noqa: BLE001 - any refusal will do
            continue
        raise ValueError("forged fixture verified: " + name)
    return [[name, encoded.hex(), code] for name, encoded, code in rows]


def main() -> None:
    sources = pathlib.Path(sys.argv[1]) if len(sys.argv) > 1 else DEFAULT
    source = json.loads((sources / "samples.json").read_bytes())
    root = bytes.fromhex(source["root_public_key"])
    originals, rejected = [], []
    for sample in source["testcases"]:
        name = sample["filename"]
        index = int(name[4:7])
        if index not in SUPPORTED | BAD_SIGNATURE | UNSUPPORTED | {INVALID_RULE}:
            continue
        encoded = (sources / name).read_bytes()
        if index in SUPPORTED:
            verify_reference(encoded, root)
            for context, validation in sample["validations"].items():
                result = "allow" if "Ok" in validation["result"] else "deny"
                originals.append([name + " " + context, encoded.hex(), validation["authorizer_code"].encode().hex(), result])
        else:
            reason = "unsupported" if index in UNSUPPORTED else ("datalog" if index == INVALID_RULE else "corruption")
            rejected.append([name, encoded.hex(), reason])
    original = (sources / "test001_basic.bc").read_bytes()
    tagged, bad_proof = v1_example(bytes.fromhex(source["root_private_key"]), dict(fields(original))[2])
    verify_reference(tagged, root)
    try:
        verify_reference(bad_proof, root)
    except ValueError:
        pass
    else:
        raise ValueError("wrong proof fixture verified")
    write_module("crypto-token", "biscuit-vectors.nra", "BiscuitVectors", [
        "python3 scripts/crypto-vectors/gen-token-biscuit.py",
        f"Eclipse Biscuit official samples, commit {PIN}.",
        "Signature payload v1 and bad proof use cryptography's Ed25519 implementation.",
    ], [
        ("root", ["root public key"], [[root.hex()]]),
        ("samples", ["official case", "token", "authorizer", "result"], originals),
        ("rejections", ["official case", "token", "reason group"], rejected),
        ("tagged", ["version 1 signed token", "version 1 token with wrong proof"], [[tagged.hex(), bad_proof.hex()]]),
        ("forged", ["alteration", "token", "error code"], forgeries(sources, root)),
    ])
    write_module("crypto-token", "biscuit-mint-vectors.nra", "BiscuitMintVectors", [
        "python3 scripts/crypto-vectors/gen-token-biscuit.py",
        f"Eclipse Biscuit official block bytes, samples at commit {PIN}.",
        "The public test keys, block v1 signatures, and seal are independently generated using cryptography.",
    ], [
        ("chain", ["root seed", "next seed", "final seed", "minted", "appended", "sealed"],
         [mint_append_seal(sources, bytes.fromhex(source["root_private_key"]), root)]),
        ("legacy_seal", ["official open v0 token", "official sealed v0 token"], [
            [original.hex(), (sources / "test020_sealed.bc").read_bytes().hex()],
        ]),
    ])



if __name__ == "__main__":
    main()
