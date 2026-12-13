"""Measure Apps030 B-W4 on a built web target. Each navigation starts in a fresh browser profile."""

import argparse
from functools import partial
from http.server import ThreadingHTTPServer
from importlib import import_module
import json
import os
from pathlib import Path
from statistics import median
import subprocess
from threading import Thread

HERE = Path(__file__).resolve().parent
MARK = "performance.getEntriesByName('neura:first-commit', 'mark')[0]?.startTime"


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument('bundle', type=Path)
    parser.add_argument('--browser', action='append', required=True)
    parser.add_argument('--out', type=Path)
    args = parser.parse_args()
    handler = partial(import_module('bundle-check').Handler, directory=args.bundle, wasm_type='application/wasm')
    reports = []
    with ThreadingHTTPServer(('127.0.0.1', 0), handler) as server:
        server.served = []
        thread = Thread(target=server.serve_forever, daemon=True)
        thread.start()
        url = f'http://127.0.0.1:{server.server_port}/'
        try:
            for browser in args.browser:
                version = subprocess.check_output([browser, '--version'], text=True).strip()
                for rate in ([1] if 'firefox' in Path(browser).name.lower() else [1, 4]):
                    samples = []
                    for _ in range(30):
                        report = json.loads(subprocess.check_output(
                            ['node', HERE / 'load-page.mjs', browser, url, '60', MARK],
                            text=True, env=dict(os.environ, NEURA_PAGE_CPU=str(rate)), timeout=260))
                        if report['value'] is None:
                            raise RuntimeError('page did not commit')
                        samples.append(report['value'])
                    p95 = sorted(samples)[28]
                    print(f'{version} CPU x{rate}, 30 loads, median {median(samples):.1f} ms, p95 {p95:.1f} ms', flush=True)
                    reports.append(dict(browser=version, rate=rate, ms=samples))
                    if args.out:
                        args.out.write_text(json.dumps(reports, indent=2) + '\n')
        finally:
            server.shutdown()
            thread.join()


if __name__ == '__main__':
    main()
