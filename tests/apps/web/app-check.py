"""Run a Neura web application in headless browsers: tests/apps/web/app/app.nra, mounted with Std.Web.mount on
the browser runtime, driven by app-test.mjs, and the portfolio of tests/apps/web/portfolio/portfolio.nra (router,
deep link, contact form with validation over Std.Ui.Controls), driven by portfolio-test.mjs. Each image's native run
must first report that the ui services are not granted. tests/apps/web/events/events.nra, driven by
events-test.mjs, covers the mount errors 1, 3 and 100, the event kinds beyond click, input and submit, the input
overflow and reset. Then bundles the walkthrough's example
(examples/apps/web-counter/app.nra, which docs/apps/WebApp.md shows verbatim) and the test application with
scripts/build-web-bundle.py, and loads both bundles in each browser with bundle-probe.mjs added to the page.

Exits 77 (skipped) when the browser runtime was not built or no browser is given, as the other web checks do."""

import argparse
import html
import json
from pathlib import Path
import re
import shutil
import subprocess
import sys
from tempfile import TemporaryDirectory

HERE = Path(__file__).resolve().parent
ROOT = HERE.parents[2]
sys.path.insert(0, str(ROOT / 'tests/wasm'))
from importlib import import_module  # noqa: E402

host_check = import_module('check-host')

SKIP = 77


def page(work, image, module, routing='hash'):
    """index.html links the image's stylesheets in the order of its .styles.json, as a bundle's page does, and names
    the routing mode for the journey. References are absolute, so the page also loads at a deep path."""
    links = ''
    listing = Path(f'{image}.styles.json')
    if listing.exists():
        for path in json.loads(listing.read_text())['stylesheets']:
            links += f'<link rel="stylesheet" href="/{html.escape(path)}">'
    (work / 'index.html').write_text('<!doctype html><meta charset="utf-8"><title>Neura web app check</title>'
                                     f'<meta name="neura-routing" content="{routing}">'
                                     f'{links}<div id="app"></div><script type="module" src="/{module}"></script>')
    return links.count('<link')


def main():
    host_check.utf8_output()
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument('--neura', required=True, type=Path)
    parser.add_argument('--wasm', default=ROOT / 'build/wasm-runtime', type=Path)
    host_check.add_browser_arguments(parser)
    parser.add_argument('--no-optimize', action='store_true', help='disable optimization for journey images')
    parser.add_argument('--only', action='append', default=[],
                        help='run only this journey (app, portfolio, tasks, ...) or "bundle"; repeatable')
    args = parser.parse_args()
    try:
        browsers = host_check.found_browsers(args)
    except host_check.BrowsersMissing as error:
        print(f'FAIL {error}', file=sys.stderr)
        return 1
    if not (args.wasm / 'nvm.wasm').exists() or not browsers or not shutil.which('node'):
        print(f'skipped: needs {args.wasm}/nvm.wasm (the wasm-runtime preset) and a browser', file=sys.stderr)
        return SKIP
    with TemporaryDirectory(prefix='neura-web-app-') as path:
        work = Path(path)
        # Name, source, journey module, linked stylesheets, routing mode, and the path the browser opens.
        journeys = (('app', HERE / 'app/app.nra', 'app-test.mjs', 1, 'hash', '/'),
                    ('portfolio', HERE / 'portfolio/portfolio.nra', 'portfolio-test.mjs', 0, 'hash', '/'),
                    ('portfolio-history', HERE / 'portfolio/portfolio.nra', 'portfolio-test.mjs', 0, 'history',
                     '/projects/neura'),
                    ('tasks', HERE / 'tasks/tasks.nra', 'tasks-test.mjs', 0, 'hash', '/'),
                    ('endpoints', HERE / 'endpoints/endpoints.nra', 'endpoints-test.mjs', 0, 'hash', '/'),
                    ('events', HERE / 'events/events.nra', 'events-test.mjs', 1, 'hash', '/'))
        for name, source, module, linked, routing, start in journeys:
            if args.only and name not in args.only:
                continue
            directory = work / name
            directory.mkdir()
            image = directory / 'app.nvr'
            target = ['--app-target=web'] if name == 'endpoints' else []
            if args.no_optimize:
                target.append('--no-optimize')
            subprocess.run([args.neura, 'build', *target, source, '-o', image], cwd=ROOT, check=True, timeout=120)
            native = subprocess.run([args.neura, 'run', image], capture_output=True, text=True, timeout=60)
            # A desktop renderer also imports the browser-only bridge. A native
            # execution must refuse that import before it reaches the mount.
            if name == 'endpoints':
                refusal = 'neura.bridge.call version 1) is not available'
                output = native.stderr
            else:
                refusal = 'the ui capability is not granted'
                output = native.stdout
            if native.returncode == 0 or refusal not in output:
                raise SystemExit(f'{name}: native run: expected {refusal}, got {native.returncode}: '
                                 f'{native.stdout}{native.stderr}')
            print(f'{name}: native: {output.strip().splitlines()[-1]}')
            for copied in (args.wasm / 'nvm.wasm', args.wasm / 'nvm.mjs', HERE / module,
                           *(ROOT / 'hosts/web' / file for file in ('nvm.js', 'dom.mjs', 'ui.mjs', 'ui-wire.mjs', 'fetch.mjs'))):
                shutil.copy(copied, directory / copied.name)
            sheets = page(directory, image, module, routing)
            if sheets != linked:
                raise SystemExit(f'{name}: expected {linked} linked stylesheets, found {sheets}')
            for browser in browsers:
                version = host_check.browser_version(browser)
                report = host_check.run_browser(browser, directory, path=start, fallback=routing == 'history')
                if 'error' in report:
                    raise SystemExit(f'{name}: {version}: {report["error"]}')
                steps = '; '.join(step['name'] + (f' {step["ms"]} ms' if 'ms' in step else '') for step in report['steps'])
                print(f'{name}: {version}: {len(report["steps"])} steps passed ({steps})')
        if not args.only or 'bundle' in args.only:
            walkthrough(args, work, browsers)
    return 0


def probe(bundle, work, browser, path='/', base=None):
    """Loads a copy of `bundle` with bundle-probe.mjs added to its page and returns the probe's report. A bundle
    built for history routing under `base` is opened at `path`, with index.html answering every application path."""
    copy = work / f'probe-{bundle.name}'
    shutil.copytree(bundle, copy)
    shutil.copy(HERE / 'bundle-probe.mjs', copy / 'bundle-probe.mjs')
    index = (copy / 'index.html').read_text()
    source = f'{base}bundle-probe.mjs' if base else './bundle-probe.mjs'
    (copy / 'index.html').write_text(index.replace('</head>', f'<script type="module" src="{source}"></script>\n</head>'))
    report = host_check.run_browser(browser, copy, path=path, fallback=base is not None)
    shutil.rmtree(copy)
    if 'error' in report:
        raise SystemExit(f'bundle {bundle.name}: {report["error"]}')
    return report


def walkthrough(args, work, browsers):
    example = ROOT / 'examples/apps/web-counter/app.nra'
    document = (ROOT / 'docs/apps/WebApp.md').read_text()
    if f'```neura\n{example.read_text()}```' not in document:
        raise SystemExit('docs/apps/WebApp.md does not show examples/apps/web-counter/app.nra verbatim')
    site = work / 'site'
    bundle = site / 'portfolio'
    subprocess.run([sys.executable, ROOT / 'scripts/build-web-bundle.py', '--source', example, '--neura', args.neura,
                    '--wasm', args.wasm, '--id', 'org.example.counter', '--out', bundle], check=True, timeout=120)
    manifest = json.loads((bundle / 'bundle.json').read_text())
    sheets = [entry['path'] for entry in manifest['files'] if entry['path'].startswith('styles/')]
    if len(sheets) != 1 or not (bundle / sheets[0]).exists():
        raise SystemExit(f'expected one bundled stylesheet, found {sheets}')
    parts = site / 'parts'
    subprocess.run([sys.executable, ROOT / 'scripts/build-web-bundle.py', '--source', HERE / 'app/app.nra', '--neura',
                    args.neura, '--wasm', args.wasm, '--id', 'org.example.parts', '--out', parts], check=True,
                   timeout=120)
    manifest = json.loads((parts / 'bundle.json').read_text())
    assets = [entry for entry in manifest['files'] if entry['path'].startswith('assets/')]
    if len(assets) != 2 or any(entry['initial'] or entry['media_type'] != 'image/svg+xml'
                               or not (parts / entry['path']).exists() for entry in assets):
        raise SystemExit(f'expected two bundled SVG assets, not initial: {assets}')
    # The same application under history routing, served from the site's root and opened at a deep path: its
    # page's references start at the base, and the adapter resolves its bundled image against the bundle.
    deep = site / 'parts-history'
    built = subprocess.run([sys.executable, ROOT / 'scripts/build-web-bundle.py', '--source', HERE / 'app/app.nra',
                            '--neura', args.neura, '--wasm', args.wasm, '--id', 'org.example.parts', '--routing',
                            'history', '--base', '/', '--out', deep], check=True, timeout=120, capture_output=True,
                           text=True)
    if 'must answer every application path below /' not in built.stdout or not (deep / '404.html').exists():
        raise SystemExit(f'bundle: history routing did not state the server rule: {built.stdout}')
    index = (deep / 'index.html').read_text()
    if './' in index or 'href="/styles/' not in index:
        raise SystemExit('bundle: a history-routed page must reference its files from the base')
    for browser in browsers:
        version = host_check.browser_version(browser)
        report = probe(deep, work, browser, path='/parts/7', base='/')
        image = report.get('image', '')
        if report.get('state') != 'running' or not any(image.endswith('/' + entry['path']) for entry in assets):
            raise SystemExit(f'bundle: unexpected deep-link report {report}')
        print(f'bundle: {version}: under history routing, the deep link /parts/7 loaded the application and its '
              f'bundled image from {image.split("/", 3)[-1]}')
        report = probe(bundle, work, browser)
        if report != {'state': 'running', 'sheets': 1, 'color': 'rgb(42, 93, 176)', 'clicked': '1'}:
            raise SystemExit(f'bundle: unexpected walkthrough report {report}')
        report = probe(parts, work, browser)
        if report.get('state') != 'running' or not any(report.get('image', '').endswith(entry['path'])
                                                       for entry in assets):
            raise SystemExit(f'bundle: unexpected test application report {report}')
        print(f'bundle: {version}: the walkthrough mounted with {sheets[0]} applied and counted a click; the test '
              f'application showed its bundled image {report["image"]}')


if __name__ == '__main__':
    raise SystemExit(main())
