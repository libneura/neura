#!/usr/bin/env python3
"""The reference application's page from `neura build --target web`, in headless browsers (docs/apps/Projects.md).

Writes `neura new stock --template fullstack`, builds its web target with the real browser runtime, and opens the
bundle from a static file host at a deep path, once with application/wasm and once with
application/octet-stream for nvm.wasm (case 11): the page mounts under its content-security policy and shows the
starting parts from the shared contract. Then it builds the bundle under `neura dev` and opens it from the
development server, whose page carries the reload script. With a server host, check fullstack reloads and
a checked-parts query, authenticated action and invalidation across two signed 64-bit route IDs. Exits 77
(skipped) without Node.

usage: browser-check.py --neura <neura> --wasm <runtime directory> [--browser chromium|firefox]... [--require-all-browsers]
"""

import argparse
import json
import os
from pathlib import Path
import re
import shutil
import subprocess
import sys
from tempfile import TemporaryDirectory
import time
import urllib.request

ROOT = Path(__file__).resolve().parents[2]
WEB_TESTS = ROOT / 'tests/apps/web'
sys.path.insert(0, str(WEB_TESTS))


def load(module_path):
    import importlib.util
    spec = importlib.util.spec_from_file_location('bundle_check', module_path)
    module = importlib.util.module_from_spec(spec)
    spec.loader.exec_module(module)
    return module


MOUNTED = "document.getElementById('add') && document.documentElement.dataset.neuraState"


def page_text(browser, url, until=MOUNTED, seconds=90):
    result = subprocess.run(['node', WEB_TESTS / 'load-page.mjs', browser, url, str(seconds), until],
                            capture_output=True, text=True, timeout=seconds * 4 + 120)
    if result.stderr.strip():
        print(result.stderr.strip()[-6000:], file=sys.stderr, flush=True)
    if result.returncode != 0:
        raise RuntimeError(f'{browser} did not load {url}: {result.stderr.strip()[-500:]}')
    return json.loads(result.stdout)


def reactive_hydration(browsers, neura, project, env):
    """Check a history route, a projected form and keyed moves on both rendering paths."""
    subprocess.run([neura, 'new', project, '--template', 'fullstack'], check=True, capture_output=True)
    manifest = project / 'neura.toml'
    manifest.write_text(manifest.read_text().replace('[targets.web]', '[targets.web]\nrouting = "history"')
                        .replace('[targets.fullstack]', '[targets.fullstack]\nrender = "server"'))
    shutil.copy(Path(__file__).with_name('hydration.nra'), project / 'ui/main.nra')
    subprocess.run([neura, 'build', '--target', 'fullstack', '--update-lock'], cwd=project, env=env, check=True)
    bundle = load(WEB_TESTS / 'bundle-check.py')
    log = project / 'history.log'
    with log.open('w') as output:
        host = subprocess.Popen([neura, 'run', project / 'dist/fullstack', '--', '--listen', '127.0.0.1:0'],
                                cwd=project, env=env, stdout=output, stderr=subprocess.STDOUT)
        try:
            for _ in range(600):
                startup = log.read_text()
                match = re.search(r'listening on .*127\.0\.0\.1:(\d+)', startup)
                if match and 'ready' in startup:
                    break
                if host.poll() is not None:
                    raise RuntimeError(startup[-1000:])
                time.sleep(0.1)
            else:
                raise RuntimeError('history server failed to listen')
            path = 'item/9223372036854775807'
            with urllib.request.urlopen(f'http://127.0.0.1:{match.group(1)}/{path}', timeout=20) as response:
                markup = response.read()
            if b'data-neura-ssr' not in markup or b'<h2>9223372036854775807</h2>' not in markup:
                raise RuntimeError('history page did not render on the server: ' + repr(markup[-650:]))
        finally:
            host.terminate()
            host.wait(timeout=30)

    # Run the unmodified page code against a server frame or an empty
    # container. Delay image transfer until the form has been edited.
    site = project / 'dist/fullstack/web'
    client = (site / 'index.html').read_bytes()
    (site / 'before.js').write_text("""
        const original = globalThis.fetch;
        globalThis.editForm = input => {
            const history = document.querySelector('#history');
            for (const text of ['a', 'ab']) {
                history.value = text;
                history.dispatchEvent(new Event('input', {bubbles: true}));
            }
            const pick = document.querySelector('#pick');
            globalThis.initialChoice = pick.value;
            pick.value = 'two';
            pick.dispatchEvent(new Event('input', {bubbles: true}));
            globalThis.originalInput = input;
            input.focus();
            input.value = 'hello';
            input.setSelectionRange(1, 4);
            input.dispatchEvent(new Event('input', { bubbles: true }));
        };
        const edited = new Promise(resolve => addEventListener('DOMContentLoaded', () => {
            const input = document.querySelector('#edit');
            if (input) editForm(input);
            resolve();
        }));
        globalThis.fetch = async (...args) => {
            await edited;
            return original(...args);
        };
    """)
    check = r"""(() => {
        const state = document.documentElement.dataset;
        const input = document.querySelector('#edit');
        if (state.neuraState === 'failed') return 'failed';
        if (!input || state.neuraState !== 'running') return null;
        const resumed = state.neuraHydration === 'resumed';
        if (!resumed && !globalThis.originalInput) {
            editForm(input);
        }
        if (globalThis.initialChoice !== 'one') return 'initial selection lost';
        if (document.querySelector('p').textContent !== 'hello' || document.querySelector('b').textContent !== 'Edited')
            return null;
        if (document.querySelector('output').textContent !== 'two') return null;
        if (document.querySelector('em').textContent !== 'aab') return 'input order lost';
        if (document.querySelector('#pick').value !== 'two') return 'select lost';
        if (!globalThis.row) {
            if (document.querySelector('h2').textContent !== '9223372036854775807') return 'bad id';
            globalThis.row = document.querySelector('li');
            document.querySelector('#reverse').click();
            return null;
        }
        if (document.querySelectorAll('li')[1] !== globalThis.row) return null;
        if (!globalThis.followed) {
            if (input !== globalThis.originalInput || document.activeElement !== input ||
                input.selectionStart !== 1 || input.selectionEnd !== 4) return 'form lost';
            globalThis.followed = true;
            document.querySelector('a').click();
            return null;
        }
        if (document.querySelector('h2').textContent !== 'Home') return null;
        if (document.querySelector('h1').textContent !== 'Setup 1 effect 1' ||
            getComputedStyle(document.querySelector('section')).paddingTop !== '7px') return 'bad setup or styles';
        state.probe = state.neuraHydration;
        return true;
    })()"""
    for browser in browsers:
        for mode, body in [('resumed', markup), ('client', client)]:
            (site / 'index.html').write_bytes(body.replace(b'</head>', b'<script src="/before.js"></script></head>'))
            dom = bundle.dump(browser, site, '', 'application/wasm', until=check, page=path, fallback='/index.html')
            if f'data-probe="{mode}"' not in dom:
                raise RuntimeError(f'{browser} {mode} interaction failed: {dom[:160]} ... {dom[-800:]}')
            print(f'ok   {browser}: {mode} projected edits, focus, selection, keyed nodes and history navigation')


def hydration_browser(browser, project, markup):
    """Hold image delivery until after a click, then check adoption and recovery."""
    import base64
    import hashlib

    site = project.parent / (project.name + '-resume')
    shutil.copytree(project / 'dist/paired/web', site)
    # The development page already loads this external, same-origin script
    # before the boot module. Keep the CSP and the actual image/wasm unchanged.
    (site / 'neura-dev.js').write_text("""
        const original = globalThis.fetch;
        // Interactive fires when parsing finishes, before deferred modules.
        document.addEventListener('readystatechange', () => {
            if (document.readyState !== 'interactive') return;
            globalThis.buttonBeforeBoot = document.getElementById('add');
            buttonBeforeBoot.click();
        });
        const loaded = new Promise(resolve => addEventListener('DOMContentLoaded', () => {
            buttonBeforeBoot.click();
            resolve();
        }));
        globalThis.fetch = async (...args) => {
            await loaded;
            return original(...args);
        };
    """)
    script = re.search(rb'(<script [^>]*id="neura-resume" data-digest=")([a-f0-9]{64})">([^<]+)</script>', markup)
    if not script or b'neura-dev.js' not in markup:
        raise RuntimeError('missing server-rendered continuation or development script')
    data = base64.b64decode(script.group(3), validate=True)
    if hashlib.sha256(data).hexdigest().encode() != script.group(2):
        raise RuntimeError('wrong server-rendered continuation digest')

    def replace(data):
        return (markup[:script.start(2)] + hashlib.sha256(data).hexdigest().encode() +
                b'">' + base64.b64encode(data) + markup[script.end(3):])

    # The truncated frame still has a valid outer checksum and field lengths.
    at = 0
    while at < len(data):
        start = at
        at += 4 + int.from_bytes(data[at:at + 4], 'little')
    truncated = data[:start] + (2).to_bytes(4, 'little') + b'\x01\x80'
    probe = r"""(() => {
        const state = document.documentElement.dataset;
        const button = document.getElementById('add');
        if (state.neuraState === 'failed') return 'failed';
        if (!button || state.neuraState !== 'running' || document.querySelector('[data-neura-ssr]')) return null;
        const count = document.getElementById('count').textContent;
        if (!globalThis.clicked) {
            if (count !== INITIAL) return null;
            globalThis.clicked = true;
            button.click();
            return null;
        }
        if (count === INITIAL) return null;
        state.result = [state.neuraHydration, button === globalThis.buttonBeforeBoot, count].join('/');
        return true;
    })()"""
    bundle = load(WEB_TESTS / 'bundle-check.py')
    for name, body, expected in [
            ('resume', markup, 'resumed/true/3'),
            ('mismatch', markup.replace(b'Stock: Bolt', b'Wrong: Bolt'), 'resumed/false/1'),
            ('corrupt', markup.replace(script.group(2), b'f' * 64), 'client/true/3'),
            ('incompatible', replace(data.replace(b'neura-ui/1', b'neura-ui/0', 1)), 'client/true/3'),
            ('truncated', replace(truncated), 'client/true/3')]:
        (site / 'index.html').write_bytes(body)
        expression = probe.replace('INITIAL', "'0'" if name == 'mismatch' else "'2'")
        dom = bundle.dump(browser, site, '', 'application/wasm', until=expression, seconds=60)
        if f'data-result="{expected}"' not in dom or 'Stock: Bolt Nut Washer' not in dom:
            raise RuntimeError(f'{browser}: {name} expected {expected}, got {dom[:220]} ... {dom[-480:]}')
        print(f'ok   {browser}: {name}, node identity and clicks before and after boot')


def paired_browser(browser, neura, project, env, adapters_only):
    """Exercise successive browser reloads in a single tab on the API origin."""
    subprocess.run([neura, 'new', project, '--template', 'fullstack'], check=True, capture_output=True)
    manifest = project / 'neura.toml'
    manifest.write_text(manifest.read_text() + '\n[targets.paired]\nkind = \"fullstack\"\nweb = \"web\"\n'
                        'server = \"server\"\nrender = \"server\"\n')
    subprocess.run([neura, 'build', '--target', 'paired', '--update-lock'], cwd=project, env=env, check=True)
    log = project / 'dev.log'
    progress = project / 'browser.log'
    with log.open('w') as output:
        dev = subprocess.Popen([neura, 'dev', '--target', 'paired', '--port', '0'], cwd=project, env=env,
                               stdin=subprocess.PIPE, stdout=output, stderr=subprocess.STDOUT)
        try:
            url = None
            for _ in range(900):
                if dev.poll() is not None:
                    break
                match = re.search(r'paired at (http://127\.0\.0\.1:\d+/)', log.read_text())
                if match:
                    try:
                        with urllib.request.urlopen(match.group(1), timeout=2) as response:
                            if response.status == 200:
                                markup = response.read()
                                if b'data-neura-ssr' not in markup or b'Stock: Bolt Nut Washer' not in markup:
                                    raise RuntimeError('missing server-rendered stock page')
                                url = match.group(1)
                                break
                    except OSError:
                        pass
                time.sleep(0.1)
            if not url:
                raise RuntimeError('fullstack dev did not start: ' + log.read_text()[-1500:])
            if not adapters_only:
                hydration_browser(browser, project, markup)
            # A digest changes only with a page build. Seeing the new API
            # response after an API-only edit also requires a real page reload,
            # as the browser code below runs its request once per document.
            expression = r"""(() => {
                const boot = JSON.parse(document.getElementById('neura-boot').textContent);
                if (!READY) return null;
                if (!globalThis.probe) {
                    globalThis.probe = 'pending';
                    fetch('/parts').then(async response => {
                        if (response.ok) return [false, await response.text()];
                        return [true, await (await fetch('/products')).text()];
                    }).then(([updated, text]) => {
                        if (text === 'Bolt\nNut\nWasher\n') globalThis.probe = updated ? 'updated' : 'ready';
                    }).catch(() => { globalThis.probe = null; });
                }
                if (globalThis.probe === 'pending' || !globalThis.probe) return null;
                if (!sessionStorage.firstPage) sessionStorage.firstPage = boot.image.digest;
                if (sessionStorage.firstPage === boot.image.digest) return {progress: 'loaded'};
                if (getComputedStyle(document.body).getPropertyValue('--paired').trim() !== 'yes')
                    return {progress: 'page'};
                return globalThis.probe === 'updated' ? 'complete' : {progress: 'style'};
            })()""".replace('READY', "document.getElementById('add')" if adapters_only else
                             "(document.getElementById('add') && document.documentElement.dataset.neuraState === 'running' "
                             "&& document.documentElement.dataset.neuraHydration === 'resumed' "
                             "&& !document.getElementById('app').hasAttribute('data-neura-ssr'))")
            edits = [('loaded', 'ui/main.nra', 'Restock', 'Restock all'),
                     ('page', 'ui/base.css', '', '\nbody { --paired: yes; }\n'),
                     ('style', 'server/main.nra', '"/parts"', '"/products"')]
            with progress.open('w') as messages:
                loader = subprocess.Popen(['node', WEB_TESTS / 'load-page.mjs', browser, url, '150', expression],
                                          text=True, stdout=subprocess.PIPE, stderr=messages,
                                          env=dict(os.environ, NEURA_PAGE_PROGRESS='1'))
                try:
                    for stage, name, old, new in edits:
                        for _ in range(900):
                            if loader.poll() is not None:
                                break
                            if f'progress: {stage}' in progress.read_text():
                                source = project / name
                                text = source.read_text()
                                source.write_text(text.replace(old, new) if old else text + new)
                                break
                            time.sleep(0.1)
                    stdout, _ = loader.communicate(timeout=170)
                finally:
                    if loader.poll() is None:
                        loader.kill()
                        loader.wait()
            if loader.returncode or json.loads(stdout)['value'] != 'complete':
                raise RuntimeError('paired browser reload failed: ' + progress.read_text()[-1800:] + log.read_text()[-1200:])
            print(f'ok   {browser}: page, stylesheet and API edits in one fullstack development session')
        finally:
            dev.stdin.close()
            dev.wait(timeout=30)


# The IDs must survive JSON decoding, a row key, route rendering/parsing and
# the action URL. A Number round trip in the browser would lose a bit here.
CHECK_PARTS = r"""(() => {
    if (document.documentElement.dataset.neuraState !== 'running') return null;
    const step = globalThis.partsStep || 'home';
    const click = (link, next) => {
        if (!link) return null;
        globalThis.partsStep = next;
        link.click();
        return null;
    };
    const error = document.querySelector('[role=alert]')?.textContent;
    if (error && !error.includes('Staff access is required')) return {step, error};
    const list = document.querySelector('main a[href="#/parts"]');
    if (step === 'home') {
        if (!document.documentElement.dataset.neuraHydration) return null;
        if (document.documentElement.dataset.neuraHydration !== 'resumed') return {step, error: 'no resumption'};
        return click(list, 'inventory');
    }
    if (step === 'detail' || step === 'negative') {
        const name = document.querySelector('main h2')?.textContent;
        const quantity = document.querySelector('main p')?.textContent;
        if (!name || !quantity) return null;
        if (step === 'negative')
            return name === 'nut' && quantity === '2 in stock' ? 'complete' : {step, name, quantity};
        if (name !== 'bolt' || quantity !== '12 in stock') return {step, name, quantity};
        return click(list, 'return');
    }
    const items = document.querySelectorAll('main li');
    if (items.length !== 2) return null;
    const [nut, bolt] = items;
    const part = bolt.querySelector('a[href="#/parts/9223372036854775807"]');
    const other = nut.querySelector('a[href="#/parts/-9223372036854775808"]');
    if (part?.textContent !== 'bolt' || other?.textContent !== 'nut') return {step, error: 'wrong route IDs'};
    const quantity = bolt.querySelector('span')?.textContent;
    const button = bolt.querySelector('button');
    if (step === 'inventory' && quantity === '0 in stock') return click(button, 'denied');
    if (step === 'denied' && error) {
        if (quantity !== '0 in stock') return {step, quantity};
        document.cookie = 'neura_session=browser-test-token; Path=/; SameSite=Strict';
        return click(button, 'refetch');
    }
    if (step === 'refetch' && !error && quantity === '12 in stock') return click(part, 'detail');
    if (step === 'return' && quantity === '12 in stock') return click(other, 'negative');
    return null;
})()"""


def checked_parts(browsers, neura, project, env):
    """Use generated clients, the real browser VM and the server's migrated SQLite pool."""
    shutil.copytree(ROOT / 'examples/server/checked-parts', project,
                    ignore=shutil.ignore_patterns('dist', '.neura', 'neura.lock'))
    migration = project / 'server/migrations/0001_create_parts.sql'
    migration.write_text(migration.read_text().replace("(1, 'bolt', 0)",
                         "(9223372036854775807, 'bolt', 0), (-9223372036854775808, 'nut', 2)"))
    subprocess.run([neura, 'build', '--target', 'fullstack', '--update-lock'], cwd=project, env=env, check=True)
    for index, browser in enumerate(browsers):
        database = project / f"parts-{index}.sqlite"
        log = project / f'server-{index}.log'
        with log.open('w') as output:
            host = subprocess.Popen([neura, 'run', project / 'dist/fullstack', '--', '--listen', '127.0.0.1:0',
                                     '--sql-pool', f'main=sqlite:{database}',
                                     '--config', 'auth.staff.token=browser-test-token'],
                                    cwd=project, env=env, stdout=output, stderr=subprocess.STDOUT)
            try:
                url = None
                for _ in range(600):
                    if host.poll() is not None:
                        break
                    startup = log.read_text()
                    match = re.search(r'listening on .*127\.0\.0\.1:(\d+)', startup)
                    if match and 'ready' in startup:
                        url = f'http://127.0.0.1:{match.group(1)}/'
                        break
                    time.sleep(0.1)
                if not url:
                    if 'this build has no SQL providers (NEURA_ENABLE_SQL is off)' in log.read_text():
                        print('skipped checked-parts: this server host was built without SQL')
                        return False
                    raise RuntimeError('checked-parts did not start: ' + log.read_text()[-1500:])
                report = page_text(browser, url, CHECK_PARTS)
                if report['value'] != 'complete':
                    raise RuntimeError(f'{browser}: checked-parts failed: {report["value"]}\n'
                                       + report['html'][-2000:] + log.read_text()[-1000:])
                # Verify which row changed, independently of the UI's local state.
                request = urllib.request.Request(url + 'api/parts/', headers={'Neura-Version': '1'})
                with urllib.request.urlopen(request, timeout=10) as response:
                    inventory = json.load(response)
                if inventory != [{'id': -9223372036854775808, 'code': 'nut', 'quantity': 2},
                                  {'id': 9223372036854775807, 'code': 'bolt', 'quantity': 12}]:
                    raise RuntimeError(f'{browser}: incorrect persisted inventory: {inventory}')
                print(f'ok   {browser}: checked-parts query, auth, restock, refetch and signed 64-bit routes')
            finally:
                host.terminate()
                host.wait(timeout=30)
    return True


def main():
    for stream in (sys.stdout, sys.stderr):  # the page's own text is printed on failure
        stream.reconfigure(encoding='utf-8', errors='backslashreplace')
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument('--neura', required=True, type=Path)
    parser.add_argument('--wasm', required=True, type=Path)
    mode = parser.add_mutually_exclusive_group()
    mode.add_argument('--checked-parts-only', action='store_true', help='only exercise the SQL-backed example')
    mode.add_argument('--adapters-only', action='store_true',
                      help='only check the live server, browser DOM and reload script with a stand-in runtime')
    parser.add_argument('--browser', action='append', default=[])
    parser.add_argument('--require-all-browsers', action='store_true',
                        help='fail, instead of leaving it out, when a --browser is not found')
    args = parser.parse_args()
    if args.require_all_browsers:
        missing = [browser for browser in args.browser if not shutil.which(browser)]
        if missing:
            print(f'FAIL browsers not found: {missing}', file=sys.stderr)
            return 1
    if not shutil.which('node'):
        print('skipped: Node is not installed')
        return 77
    check = load(WEB_TESTS / 'bundle-check.py')
    browsers = args.browser or ['chromium']
    neura = args.neura.resolve()
    failures = []
    with TemporaryDirectory(prefix='neura-project-browser-') as path:
        work = Path(path)
        # The page runtime: the browser runtime's nvm.wasm and nvm.mjs beside the page modules.
        runtime = work / 'runtime'
        runtime.mkdir()
        for name in ('nvm.wasm', 'nvm.mjs'):
            shutil.copy(args.wasm / name, runtime / name)
        for module in ('ui-wire.mjs', 'dom.mjs', 'nvm.js', 'ui.mjs', 'fetch.mjs', 'early.js', 'boot.mjs'):
            shutil.copy(ROOT / 'hosts/web' / module, runtime / module)
        env = dict(os.environ, NEURA_WEB_RUNTIME=str(runtime))
        host = neura.with_name('neura-server-host.exe' if os.name == 'nt' else 'neura-server-host')
        if host.is_file():
            if not args.adapters_only:
                if not args.checked_parts_only:
                    reactive_hydration(browsers, neura, work / 'history', env)
                tested = checked_parts(browsers, neura, work / 'checked-parts', env)
                if args.checked_parts_only:
                    return 0 if tested else 77
            for index, browser in enumerate(browsers):
                paired_browser(browser, neura, work / f'paired{index}', env, args.adapters_only)
        elif args.adapters_only or args.checked_parts_only:
            print('skipped: no server host')
            return 77
        if args.adapters_only:
            return 0
        project = work / 'stock'
        subprocess.run([neura, 'new', project, '--template', 'fullstack'], check=True, capture_output=True)
        subprocess.run([neura, 'build', '--target', 'web'], cwd=project, env=env, check=True, capture_output=True)
        site = work / 'site'
        shutil.copytree(project / 'dist/web', site / 'deep/path')
        for browser in browsers:
            for wasm_type in ('application/wasm', 'application/octet-stream'):
                dom = check.dump(browser, site, 'deep/path/', wasm_type, until=MOUNTED, seconds=90)
                ok = re.search(r'Stock: Bolt Nut Washer', dom) and 'data-neura-state="running"' in dom
                print(f"{'ok  ' if ok else 'FAIL'} {browser}: the stock page mounts from a deep path ({wasm_type})")
                if not ok:
                    failures.append(f'{browser} {wasm_type}')
                    print(dom[-1500:])

        # neura dev: the page from the development server carries the reload script; a stylesheet edit is swapped.
        log = open(work / 'dev.log', 'w')
        dev = subprocess.Popen([str(neura), 'dev', '--target', 'web', '--port', '0'], cwd=project, env=env,
                               stdin=subprocess.PIPE, stdout=log, stderr=subprocess.STDOUT)
        try:
            found = None
            for _ in range(600):
                found = re.search(r'127\.0\.0\.1:(\d+)', (work / 'dev.log').read_text())
                if found:
                    break
                time.sleep(0.1)
            if not found:
                failures.append('neura dev did not start')
            else:
                url = f'http://127.0.0.1:{found.group(1)}/'
                for browser in browsers:
                    report = page_text(browser, url)
                    ok = 'neura-dev.js' in report['html'] and 'Stock: Bolt Nut Washer' in report['html']
                    print(f"{'ok  ' if ok else 'FAIL'} {browser}: the stock page mounts from neura dev")
                    if not ok:
                        failures.append(f'{browser} neura dev')
        finally:
            dev.stdin.close()
            dev.wait(timeout=30)
            log.close()
    if failures:
        print(f'{len(failures)} failed: {failures}')
        return 1
    print('project pages: all checks passed')
    return 0


if __name__ == '__main__':
    sys.exit(main())
