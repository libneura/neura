#!/usr/bin/env python3
"""Peer-chosen keys cost the same whatever their hash codes.

Json.parse's index of member names, InMemoryRateStore, TokenBucketLimiter,
DnsCache and the DNS wire compression table keep peer-chosen keys in maps
ordered by key, and DnsCache keeps its recency order in one too. This builds
tests/stdlib-scale/colliding-keys.nra and counts the steps (`--stats`) of each
structure for 2^8 and 2^10 keys that share one string hash code and for keys
that do not:

  * colliding keys take no more steps than plain keys of the same length;
  * four times the colliding keys take less than eight times the steps (a
    hash table probing one chain grows sixteenfold).

Usage: colliding_keys.py <neura>
"""
import os
import pathlib
import re
import subprocess
import sys
import tempfile

NEURA = pathlib.Path(sys.argv[1]).resolve()
SOURCE = pathlib.Path(__file__).resolve().with_name('colliding-keys.nra')
TIMEOUT = 300 * int(os.environ.get('NEURA_TEST_TIMEOUT_SCALE', '1'))
SMALL, LARGE = 8, 10


def steps(image, kind, mode, bits):
    result = subprocess.run([str(NEURA), 'run', '--stats', str(image), '--', kind, mode, 'x' * bits],
                            capture_output=True, text=True, timeout=TIMEOUT)
    found = re.search(r'steps (\d+)', result.stdout + result.stderr)
    if result.returncode != 0 or not found:
        sys.exit(f'{kind} {mode} {bits}: exit {result.returncode}\n{result.stdout}{result.stderr}')
    return int(found.group(1))


def main():
    failures = []
    with tempfile.TemporaryDirectory() as directory:
        image = pathlib.Path(directory) / 'colliding-keys.nvr'
        built = subprocess.run([str(NEURA), 'build', str(SOURCE), '-o', str(image)], capture_output=True, text=True,
                               timeout=TIMEOUT)
        if built.returncode != 0:
            sys.exit(f'build failed:\n{built.stdout}{built.stderr}')
        for kind in ('json', 'store', 'limiter', 'dns', 'wire'):
            counts = {(mode, bits): steps(image, kind, mode, bits)
                      for mode in ('plain', 'collide') for bits in (SMALL, LARGE)}
            growth = counts[('collide', LARGE)] / counts[('collide', SMALL)]
            print(f'{kind}: plain {counts[("plain", SMALL)]} -> {counts[("plain", LARGE)]}, '
                  f'colliding {counts[("collide", SMALL)]} -> {counts[("collide", LARGE)]} (x{growth:.2f})')
            for bits in (SMALL, LARGE):
                if counts[('collide', bits)] > counts[('plain', bits)] * 1.1:
                    failures.append(f'{kind}: 2^{bits} colliding keys take more steps than plain ones')
            if growth >= 8:
                failures.append(f'{kind}: steps grow x{growth:.2f} for four times the colliding keys')
    for failure in failures:
        print('FAIL ' + failure)
    return 1 if failures else 0


if __name__ == '__main__':
    sys.exit(main())
