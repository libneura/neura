"""Compare the production wasm adapter with the native reference runner."""

import argparse
from functools import partial
from http.server import SimpleHTTPRequestHandler, ThreadingHTTPServer
import json
import os
from pathlib import Path
from queue import Empty, Queue
import re
import secrets
import shutil
import signal
import subprocess
import sys
from tempfile import TemporaryDirectory
from threading import Thread


HERE = Path(__file__).resolve().parent
ROOT = HERE.parents[1]


def native_oracle(neura, image, *, options=(), arguments=(), requests=None):
    command = [neura, 'run', '--tier=0', '--stats', *options, image]
    if arguments:
        command.extend(['--', *arguments])
    result = subprocess.run(command, capture_output=True, text=True, timeout=30)
    counts = re.search(r'stats: steps (\d+), peak heap cells (\d+)(?:, peak stack cells (\d+))?, host requests (\d+)',
                       result.stderr)
    if not counts:
        raise ValueError(result.stderr)
    steps, heap, stack, calls = counts.groups()
    trap = re.search(r'^.*: trap: (.+)$', result.stderr, re.MULTILINE)
    if requests is None:
        lines = result.stdout.splitlines(keepends=True)
        requests = [f'{index}:{line}' for index, line in enumerate(lines)]
    if len(requests) != int(calls):
        raise ValueError(f'{image} reported {calls} requests for {requests!r}')
    return dict(kind='trapped' if trap else 'completed', status=result.returncode, steps=steps,
                heap=heap, stack=stack or '0', diagnostic=trap.group(1) if trap else '', requests=''.join(requests))


def make_fixtures(neura, wasm, work):
    for source in (wasm / 'nvm.wasm', wasm / 'nvm.mjs', ROOT / 'hosts/web/nvm.js', ROOT / 'hosts/web/ui-wire.mjs', HERE / 'host.mjs'):
        shutil.copy(source, work / source.name)
    (work / 'package.json').write_text('{"type":"module"}\n')
    (work / 'index.html').write_text('<!doctype html><meta charset="utf-8"><script type="module" src="/host.mjs"></script>')
    sources = {
        'hello': ROOT / 'examples/hello-world/hello-world.nra',
        'overflow': ROOT / 'tests/backend/traps/overflow.nra',
        'clock': HERE / 'clock.nra',
        'roots': HERE / 'roots.nra',
        'taskRoots': HERE / 'task-roots.nra',
        'textSnapshot': HERE / 'text-snapshot.nra',
        'listObjects': HERE / 'list-objects.nra',
        'calls': ROOT / 'tests/backend/tier/program-calls.nra',
        'guardedSlot': HERE / 'guarded-slot.nvra',
        'emptyState': HERE / 'empty-state.nvra',
        'stateBounds': HERE / 'state-bounds.nra',
        'regions': ROOT / 'tests/backend/programs/array-regions.nra',
        'appendRuns': ROOT / 'tests/fuzz/seeds/append-run-clamps.nra',
        'sha256': ROOT / 'tests/benchmarks/sha256.nra',
        'sorting': ROOT / 'tests/benchmarks/sort.nra',
        'kernelState': ROOT / 'tests/stdlib/sha256/traps/update-after-finish.nra',
        # Lowered float operations in nvm.wasm against the native reference.
        'floats': ROOT / 'tests/backend/programs/floats.nra',
    }
    oracles = {}
    for name, source in sources.items():
        image = work / f'{name}.nvr'
        command = 'assemble' if source.suffix == '.nvra' else 'build'
        subprocess.run([neura, command, source, '-o', image], cwd=ROOT, check=True, timeout=30)
        if name == 'clock':
            oracles[name] = native_oracle(
                neura, image, options=('--replay', HERE / 'clock.trace'), arguments=('héllo',),
                requests=['0:héllo\n', '1:wall', '2:2026-11-09T19:30:15.250Z\n',
                          '3:monotonic', '4:monotonic', '5:PT0.000000001S\n'])
        elif name == 'sha256' or name == 'sorting':
            oracles[name] = native_oracle(neura, image, arguments=('6000' if name == 'sha256' else '600',))
        elif name == 'calls':
            oracles[name] = native_oracle(neura, image, arguments=('calls', '35'))
            oracles['callLimit'] = native_oracle(neura, image, arguments=('calls', '35'), options=('--max-steps', '17307'))
        else:
            oracles[name] = native_oracle(neura, image)
    oracles['stepLimit'] = native_oracle(neura, work / 'regions.nvr', options=('--max-steps', '11'))
    oracles['appendLimit'] = native_oracle(neura, work / 'appendRuns.nvr', options=('--max-steps', '119'))
    oracles['listLimit'] = native_oracle(neura, work / 'listObjects.nvr', options=('--max-steps', '16403'))
    # The image of tests/lift/portable.cmake, built natively; nvm.wasm must lift every hint of it.
    subprocess.run([neura, 'build', ROOT / 'tests/lift/portable/graphs.nra', '-o', work / 'portable.nvr'], cwd=ROOT,
                   check=True, timeout=60)
    oracles['portable'] = {'status': subprocess.run([neura, 'run', work / 'portable.nvr'], timeout=60).returncode}
    (work / 'oracles.json').write_text(json.dumps(oracles))


# The media types of the files a page and its modules are made of, fixed here: a test's file host must not take
# them from the machine's tables (on Windows `mimetypes` reads the registry, where an entry can serve a module
# script as text/plain, which a browser refuses without any error in the page). The real hosts set these types
# themselves: the bundle's media table (src/app/project.cpp, `media_types`, recorded in bundle.json) is what
# `neura dev` sends (src/app/dev.cpp, the Content-Type header of its responses).
MEDIA_TYPES = {'.html': 'text/html', '.js': 'text/javascript', '.mjs': 'text/javascript',
               '.wasm': 'application/wasm', '.css': 'text/css', '.json': 'application/json'}


class FixedMediaTypes:
    """Mixin for a SimpleHTTPRequestHandler: the types of MEDIA_TYPES, whatever the machine's tables say."""

    def guess_type(self, path):
        return MEDIA_TYPES.get(os.path.splitext(str(path))[1].lower()) or super().guess_type(path)


class Recording:
    """Mixin for a file host that remembers each response (method, path, status, media type) in
    `server.served`, so a page that never reports can be told from one whose files were not served as
    expected (a module script served with a media type a browser refuses is the case this was written
    for: the media types come from the platform's own tables, which differ on Windows)."""

    def send_response(self, code, message=None):
        self._recorded = [self.command, self.path, code, '']
        super().send_response(code, message)

    def send_header(self, keyword, value):
        if keyword.lower() == 'content-type' and getattr(self, '_recorded', None):
            self._recorded[3] = value
        super().send_header(keyword, value)

    def end_headers(self):
        served = getattr(self.server, 'served', None)
        if served is not None and getattr(self, '_recorded', None):
            served.append(tuple(self._recorded))
        super().end_headers()


def served_text(server):
    """The responses a file host sent, one per line, for a failure message."""
    lines = [f'{method} {path} -> {code} {kind or "(no media type)"}' for method, path, code, kind in
             getattr(server, 'served', [])]
    return 'the host served:\n  ' + ('\n  '.join(lines[-60:]) if lines else '(nothing: the page never asked)')


class Handler(FixedMediaTypes, Recording, SimpleHTTPRequestHandler):
    def log_message(self, *_):
        pass

    def do_GET(self):
        # The server rule of history routing: an application path that names no file is answered with index.html.
        if getattr(self.server, 'fallback', False) and not Path(self.translate_path(self.path)).exists():
            self.path = '/index.html'
        super().do_GET()

    def do_POST(self):
        size = int(self.headers.get('Content-Length', '0'))
        if self.path != f'/result?{self.server.token}' or not 0 < size < 4 * 1024 * 1024:
            self.send_error(400)
            return
        self.server.reports.put(json.loads(self.rfile.read(size)))
        self.send_response(204)
        self.end_headers()


class BrowsersMissing(Exception):
    pass


def add_browser_arguments(parser, default=()):
    """The --browser and --require-all-browsers options of the browser checks. `default` names the browsers used
    when no --browser is given."""
    parser.add_argument('--browser', action='append', default=[],
                        help='a browser to run, by name on PATH or by path; repeatable'
                             + (f' (default: {", ".join(default)})' if default else ''))
    parser.add_argument('--require-all-browsers', action='store_true',
                        help='fail, instead of leaving it out, when a --browser is not found')
    parser.set_defaults(default_browsers=list(default))


def found_browsers(args):
    """The browsers of the --browser options (or the default list) that exist, by name on PATH or by path. A
    browser that is not found is left out, or with --require-all-browsers raises BrowsersMissing."""
    names = args.browser or args.default_browsers
    browsers = [browser for browser in names if shutil.which(browser)]
    if args.require_all_browsers and len(browsers) != len(names):
        raise BrowsersMissing(f'browsers not found: {[name for name in names if name not in browsers]}')
    return browsers


def browser_version(browser):
    """The browser's name and version. Chrome and Edge on Windows print nothing for --version (and may open a
    window), so there the executable's version resource is read instead."""
    if os.name == 'nt':
        found = shutil.which(browser) or browser
        quoted = found.replace("'", "''")  # a single-quoted PowerShell string doubles its quotes
        script = f"(Get-Item -LiteralPath '{quoted}').VersionInfo | ForEach-Object {{ $_.ProductName + ' ' + $_.ProductVersion }}"
        return subprocess.check_output(['powershell', '-NoProfile', '-NonInteractive', '-Command', script],
                                       text=True, timeout=30).strip()
    return subprocess.check_output([browser, '--version'], text=True, timeout=10).strip()


def stop_browser(process):
    """Ends the browser and every process it started."""
    if os.name == 'nt':
        # The browser runs in a process group of its own; taskkill /T ends its tree.
        subprocess.run(['taskkill', '/T', '/F', '/PID', str(process.pid)], stdout=subprocess.DEVNULL,
                       stderr=subprocess.DEVNULL)
        try:
            process.wait(timeout=10)
        except subprocess.TimeoutExpired:
            pass
        return
    for sig in (signal.SIGTERM, signal.SIGKILL):
        try:
            os.killpg(process.pid, sig)
        except ProcessLookupError:
            pass
        try:
            process.wait(timeout=3)
            break
        except subprocess.TimeoutExpired:
            continue


def run_browser(browser, work, timeout=45, path='/', fallback=False, handler=Handler, chromium_flags=()):
    """Serves `work` and opens `path` in `browser` until the page posts its report. With `fallback`, a path that
    names no file is answered with index.html, as a host serving a history-routed application must. `handler` is a
    subclass of Handler that serves more, such as a proxy to a backend. `chromium_flags` are added to the command
    line of a browser that is not Firefox."""
    with ThreadingHTTPServer(('127.0.0.1', 0), partial(handler, directory=work)) as server:
        server.fallback = fallback
        server.reports = Queue()
        server.served = []
        server.token = secrets.token_hex(20)
        thread = Thread(target=server.serve_forever, daemon=True)
        thread.start()
        try:
            # Keep browser profiles and logs outside the served directory.
            # On Windows a profile file can stay open for a moment after taskkill ended the browser tree, and
            # removing it then raises PermissionError: a leftover in the temporary directory is not a failure.
            with TemporaryDirectory(prefix='neura-wasm-browser-', ignore_cleanup_errors=os.name == 'nt') as tmp:
                profile = Path(tmp) / 'profile'
                profile.mkdir()
                log = Path(tmp) / 'browser.log'
                if 'firefox' in Path(browser).name:
                    flags = ['--headless', '--no-remote', '--profile', str(profile)]
                else:
                    flags = ['--headless', '--disable-gpu', '--disable-background-networking', '--disable-sync',
                             '--no-first-run', f'--user-data-dir={profile}', *chromium_flags]
                address = f'http://127.0.0.1:{server.server_port}{path}?{server.token}'
                with log.open('wb') as output:
                    group = ({'creationflags': subprocess.CREATE_NEW_PROCESS_GROUP} if os.name == 'nt'
                             else {'start_new_session': True})
                    process = subprocess.Popen([browser, *flags, address], stdout=output, stderr=subprocess.STDOUT,
                                               **group)
                    try:
                        report = server.reports.get(timeout=timeout)
                    except Empty as error:
                        raise RuntimeError(f"{log.read_text(errors='replace')[-4096:]}\n{served_text(server)}") from error
                    finally:
                        stop_browser(process)
                return report
        finally:
            server.shutdown()
            thread.join()


def print_report(label, report):
    if 'error' in report:
        raise ValueError(f'{label}: {report["error"]}')
    cases = report['outcomes']
    longest = max(cases, key=lambda outcome: outcome['maxProofMs'])
    proof_ms = longest['maxProofMs']
    print(f'{label}: {len(cases)} oracle comparisons; {report["yields"]} driven yields; '
          f'{report["denied"]} busy idle callbacks skipped; longest explicit idle proof {proof_ms:.3f} ms '
          f'({longest["name"]}, tier {longest["tier"]}, slice {longest["budget"]})')
    print(f'  native hints in nvm.wasm: {report["portable"]}')
    if report['browserPauses']:
        print(f'  {len(report["browserPauses"])} requestIdleCallback proofs, '
              f'longest {max(report["browserPauses"]):.3f} ms')


def utf8_output():
    """Print in UTF-8 whatever the console's code page is: page text and the checks' own PASS lines hold characters
    (U+2713, a page's own words) that a Windows console's cp1252 cannot encode, and an error there would replace the
    result of a check that had passed. A character that still cannot be written is escaped, never raised."""
    for stream in (sys.stdout, sys.stderr):
        stream.reconfigure(encoding='utf-8', errors='backslashreplace')


def main():
    utf8_output()
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument('--neura', required=True, type=Path)
    parser.add_argument('--wasm', default=ROOT / 'build/wasm-runtime', type=Path)
    parser.add_argument('--browser', action='append', default=[], help='chromium or firefox executable')
    args = parser.parse_args()
    with TemporaryDirectory(prefix='neura-wasm-host-') as path:
        work = Path(path)
        make_fixtures(args.neura.resolve(), args.wasm.resolve(), work)
        report = subprocess.check_output(['node', work / 'host.mjs'], text=True, timeout=45)
        print_report('Node', json.loads(report))
        for browser in args.browser:
            version = browser_version(browser)
            print_report(version, run_browser(browser, work))


if __name__ == '__main__':
    main()
