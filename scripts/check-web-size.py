#!/usr/bin/env python3
"""Measure the release runtime and, optionally, all initial files in a web bundle (Apps030 B-W1 to B-W3)."""

import argparse
import json
from pathlib import Path
import subprocess

ROOT = Path(__file__).resolve().parents[1]
MEASURE = """
const fs = require('node:fs');
const zlib = require('node:zlib');
const paths = JSON.parse(fs.readFileSync(0, 'utf8'));
const sizes = paths.map(path => {
    const data = fs.readFileSync(path);
    const params = { [zlib.constants.BROTLI_PARAM_QUALITY]: 11 };
    return [data.length, zlib.brotliCompressSync(data, {params}).length];
});
console.log(JSON.stringify(sizes));
"""


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument('bundle', type=Path, nargs='?', help='output of neura build --target web')
    parser.add_argument('--wasm', type=Path, default=ROOT / 'build/wasm-runtime')
    args = parser.parse_args()
    files = [args.wasm / 'nvm.wasm', ROOT / 'hosts/web/nvm.js']
    if args.bundle:
        folder = args.bundle.resolve()
        manifest = json.loads((folder / 'bundle.json').read_bytes())
        for entry in manifest['files']:
            name = entry['path']
            if not entry['initial']:
                continue
            path = (folder / name).resolve()
            if folder not in path.parents or path.stat().st_size != entry['bytes']:
                parser.error(f'invalid bundle file {name}')
            files.append(path)
        if len(files) == 2:
            parser.error('bundle lists no initial files')
    sizes = json.loads(subprocess.check_output(['node', '-e', MEASURE], text=True, input=json.dumps(list(map(str, files)))))
    failed = False
    for name, (size, compressed), raw_limit, limit in [
            ('B-W1 nvm.wasm', sizes[0], 4 << 20, 1280 << 10),
            ('B-W2 nvm.js', sizes[1], 64 << 10, 20 << 10)]:
        print(f'{name} {size:,} bytes, Brotli 11 {compressed:,} bytes')
        failed |= size > raw_limit or compressed > limit
    if args.bundle:
        total = sum(row[1] for row in sizes[2:])
        print(f'B-W3 {len(files) - 2} initial files, Brotli 11 {total:,} bytes')
        failed |= total > 2 << 20
    if failed:
        raise SystemExit('browser size budget exceeded')


if __name__ == '__main__':
    main()
