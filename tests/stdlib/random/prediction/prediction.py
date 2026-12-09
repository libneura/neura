#!/usr/bin/env python3
"""Whether an observer can predict a Std.Random.Random from what it sends.

observer.nra prints two traceparent headers (TraceParent.start: a 16-byte
trace ID and an 8-byte span ID, from fill_bytes, so three 64-bit outputs
each, least significant byte first), then the IDs of five DNS queries
(StubResolver: next_int_below(65536), bits 32 to 47 of an output) and a
version 4 UUID (Uuid.random: 16 bytes of fill_bytes), all from one Random.

xoshiro256** is linear over GF(2) once its output scrambler (times 5,
rotate by 7, times 9) is undone, so the six outputs in the headers give its
whole state; the attack below solves for it and predicts the DNS IDs and
the UUID.

1. Random.from_entropy(): the prediction matches. This checks that the
   attack works, and is what the documentation says of that generator.
2. SecureRandom.create(): the prediction does not match, nor can the state be
   recovered as xoshiro256**'s.
"""

import argparse
import pathlib
import subprocess
import sys
import tempfile

HERE = pathlib.Path(__file__).resolve().parent
M = (1 << 64) - 1


def rotl(x, k):
    return ((x << k) | (x >> (64 - k))) & M


def step(state):
    s0, s1, s2, s3 = state
    out = (rotl((s1 * 5) & M, 7) * 9) & M
    t = (s1 << 17) & M
    s2 ^= s0
    s3 ^= s1
    s1 ^= s2
    s0 ^= s3
    s2 ^= t
    s3 = rotl(s3, 45)
    return out, [s0, s1, s2, s3]


INV9 = pow(9, -1, 1 << 64)
INV5 = pow(5, -1, 1 << 64)


def unscramble(output):
    """s1 of the step that gave `output`."""
    return (rotl((output * INV9) & M, 57) * INV5) & M


def symbolic_step(state):
    """The linear state transition on symbolic words: each bit a 256-bit mask over the unknown first state."""
    s0, s1, s2, s3 = [list(word) for word in state]
    t = [0] * 17 + s1[:47]
    s2 = [a ^ b for a, b in zip(s2, s0)]
    s3 = [a ^ b for a, b in zip(s3, s1)]
    s1 = [a ^ b for a, b in zip(s1, s2)]
    s0 = [a ^ b for a, b in zip(s0, s3)]
    s2 = [a ^ b for a, b in zip(s2, t)]
    s3 = [s3[(i - 45) % 64] for i in range(64)]
    return [s0, s1, s2, s3]


def recover(outputs):
    """The first state that gives `outputs`, or None when they do not determine one."""
    symbols = [[1 << (64 * w + i) for i in range(64)] for w in range(4)]
    rows = []
    for output in outputs:
        value = unscramble(output)
        rows.extend((symbols[1][i], (value >> i) & 1) for i in range(64))
        symbols = symbolic_step(symbols)
    pivots = {}
    for mask, bit in rows:
        for p, (pivot_mask, pivot_bit) in pivots.items():
            if mask >> p & 1:
                mask ^= pivot_mask
                bit ^= pivot_bit
        if mask:
            top = mask.bit_length() - 1
            for q in list(pivots):
                if pivots[q][0] >> top & 1:
                    pivots[q] = (pivots[q][0] ^ mask, pivots[q][1] ^ bit)
            pivots[top] = (mask, bit)
        elif bit:
            return None  # inconsistent: no xoshiro256** state gives these outputs
    if len(pivots) < 256:
        return None
    bits = {p: bit for p, (_, bit) in pivots.items()}
    return [sum(bits[64 * w + i] << i for i in range(64)) for w in range(4)]


def predict(lines):
    words = []
    for line in lines:
        if line.startswith("traceparent "):
            _, trace, span, _ = line.split(" ")[1].split("-")
            for text in (trace[:16], trace[16:], span):
                words.append(int.from_bytes(bytes.fromhex(text), "little"))
    state = recover(words)
    if state is None:
        return None
    for _ in words:
        _, state = step(state)
    ids = []
    for _ in range(5):
        output, state = step(state)
        ids.append((output >> 32) & 0xFFFF)
    raw = bytearray()
    for _ in range(2):
        output, state = step(state)
        raw += output.to_bytes(8, "little")
    raw[6] = (raw[6] & 15) | 64
    raw[8] = (raw[8] & 63) | 128
    text = raw.hex()
    uuid = f"{text[:8]}-{text[8:12]}-{text[12:16]}-{text[16:20]}-{text[20:]}"
    return [f"dns-id {i}" for i in ids] + [f"uuid {uuid}"]


def main():
    parser = argparse.ArgumentParser()
    parser.add_argument("--neura", required=True)
    args = parser.parse_args()
    failures = []
    with tempfile.TemporaryDirectory() as scratch:
        image = pathlib.Path(scratch) / "observer.nvr"
        subprocess.run([args.neura, "build", str(HERE / "observer.nra"), "-o", str(image)], check=True)
        for mode, predictable in (("entropy", True), ("secure", False)):
            for run in range(3):
                result = subprocess.run([args.neura, "run", "--deny-all", "--allow-entropy", str(image), "--", mode],
                                        capture_output=True, text=True, timeout=120)
                lines = result.stdout.strip().split("\n")
                if result.returncode != 0 or len(lines) != 8:
                    failures.append(f"{mode}: the observer failed: {result.stdout!r} {result.stderr!r}")
                    continue
                predicted = predict(lines)
                matched = predicted == lines[2:]
                print(f"{mode} run {run + 1}: state {'recovered' if predicted else 'not recovered'}, "
                      f"prediction {'matches' if matched else 'does not match'}")
                if matched != predictable:
                    failures.append(f"{mode}: expected the prediction to {'match' if predictable else 'fail'}")
        # Without the entropy capability SecureRandom.create() fails; it never falls back.
        result = subprocess.run([args.neura, "run", "--deny-all", str(image), "--", "secure"], capture_output=True,
                                text=True, timeout=120)
        print("secure, entropy denied:", result.stdout.strip())
        if not result.stdout.startswith("error CapabilityDenied: ") or result.returncode != 1:
            failures.append(f"secure without entropy: {result.stdout!r}")
    for failure in failures:
        print("FAIL:", failure)
    return 1 if failures else 0


if __name__ == "__main__":
    sys.exit(main())
