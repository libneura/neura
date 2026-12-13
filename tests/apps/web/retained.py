"""Run the full Apps030 browser retention workload with VM root inspection."""

import argparse
from importlib import import_module
from pathlib import Path
import shutil
import subprocess
import sys
from tempfile import TemporaryDirectory

HERE = Path(__file__).resolve().parent
ROOT = HERE.parents[2]
sys.path.insert(0, str(ROOT / 'tests/wasm'))
host_check = import_module('check-host')
app_check = import_module('app-check')


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument('--neura', required=True, type=Path)
    parser.add_argument('--wasm', default=ROOT / 'build/wasm-runtime', type=Path)
    parser.add_argument('--browser', action='append', required=True)
    args = parser.parse_args()
    with TemporaryDirectory(prefix='neura-retained-') as path:
        work = Path(path)
        image = work / 'app.nvr'
        subprocess.run([args.neura, 'build', HERE / 'bench/growth.nra', '-o', image], check=True)
        for source in (args.wasm / 'nvm.wasm', args.wasm / 'nvm.mjs', HERE / 'retained.mjs',
                       *(ROOT / 'hosts/web' / file for file in ('nvm.js', 'dom.mjs', 'ui.mjs', 'ui-wire.mjs'))):
            shutil.copy(source, work)
        app_check.page(work, image, 'retained.mjs')
        for browser in args.browser:
            report = host_check.run_browser(browser, work, timeout=2400)
            print(browser, report, flush=True)
            if 'error' in report:
                raise SystemExit(report['error'])
            before, after = report['samples']
            if (before['mounts'], after['mounts'], report['clicks'], report['closed']) != (100, 10000, 100000, 10000):
                raise SystemExit('incomplete mount sequence')
            for key in ('nodes', 'listeners', 'templates', 'queued', 'open', 'subscribers', 'handles'):
                if before[key] != after[key]:
                    raise SystemExit(f'{key} changed across mounts')
            # The displayed decimal count grows from 1000 to 100000.
            extra = after['textBytes'] - before['textBytes']
            if after['cells'] - before['cells'] != extra or extra > 2:
                raise SystemExit('reachable cells grew across mounts')


if __name__ == '__main__':
    main()
