#!/usr/bin/env python3
"""`neura new` and its templates (docs/design/Projects030.md, order of work step 5; cases 17 and 40).

Writes a project from each template, through `neura new` and through `neura-new` directly, checks that both are
identical and that the output depends only on the template, the name and the id, then builds every target of
each (the web targets with a stand-in browser runtime) and asks the fullstack server for its parts. Checks that a
directory holding a file is refused with nothing written, and that examples/apps/stock is the fullstack template
named `stock`.

On Windows the fullstack server runs only where this build has neura-server-host.exe, and the desktop targets
are built only where it has the native launcher; otherwise those cases say that they are not run. Under the
sanitizers (NEURA_TEST_SANITIZERS=1) the desktop targets are not built either: a sanitized native child is larger
than W-1, the 64 MiB limit of one bundle file, which a desktop target cannot raise.

usage: new.py <neura> <source directory> <scratch directory>
"""

import base64
import hashlib
import json
import os
from pathlib import Path
import re
import shutil
import socket
import subprocess
import sys
import time
import urllib.error
import urllib.request

NEURA = Path(sys.argv[1]).resolve()
SOURCE = Path(sys.argv[2]).resolve()
SCRATCH = Path(sys.argv[3]).resolve()
TARGETS = {'web': ['web'], 'server': ['server'], 'desktop': ['web', 'desktop'],
           'fullstack': ['web', 'server', 'desktop', 'fullstack']}
WINDOWS = os.name == 'nt'
EXE = '.exe' if WINDOWS else ''
# The server host is part of every POSIX build; on Windows it comes with the Windows server host.
SERVER_HOST = not WINDOWS or (NEURA.parent / f'neura-server-host{EXE}').exists()
# A desktop target's child is a native executable, which needs this system's native launcher.
NATIVE = any((NEURA.parent / 'lib/neura/launchers').glob(f'*/neura-launcher{EXE}'))
SANITIZED = os.environ.get('NEURA_TEST_SANITIZERS') == '1'
failures = []


def check(condition, what):
    print(('ok   ' if condition else 'FAIL ') + what)
    if not condition:
        failures.append(what)


def run(*args, cwd=None, env=None, tool=None):
    executable = NEURA.parent / (tool + EXE) if tool else NEURA
    return subprocess.run([str(executable), *map(str, args)], cwd=cwd, env=env, stdout=subprocess.PIPE,
                          stderr=subprocess.PIPE, text=True, encoding='utf-8', errors='replace', timeout=600)


def read(path):
    with open(path, encoding='utf-8', newline='') as file:
        return file.read()


def write(path, text):
    with open(path, 'w', encoding='utf-8', newline='') as file:
        file.write(text)


def tree(root):
    return {str(p.relative_to(root)): p.read_bytes() for p in sorted(root.rglob('*')) if p.is_file()}


def runtime():
    directory = SCRATCH / 'web-runtime'
    directory.mkdir(parents=True, exist_ok=True)
    (directory / 'nvm.wasm').write_bytes(b'\0asm\x01\0\0\0stand-in runtime')
    (directory / 'nvm.mjs').write_text('export default async function () {}\n')
    for module in ('ui-wire.mjs', 'dom.mjs', 'nvm.js', 'ui.mjs', 'fetch.mjs', 'early.js', 'boot.mjs'):
        shutil.copy(SOURCE / 'hosts/web' / module, directory / module)
    return directory


def free_port():
    with socket.socket() as probe:
        probe.bind(('127.0.0.1', 0))
        return probe.getsockname()[1]


def check_resume(body, path):
    # The host, not the worker, binds the continuation to the verified page.
    config = json.loads(body.split('id="neura-boot">', 1)[1].split('</script>', 1)[0])
    block = re.search(r'id="neura-resume" data-digest="([a-f0-9]{64})">([^<]+)</script><div id="app" data-neura-ssr>', body)
    if not block:
        check(False, f'missing continuation before the mount for {path}')
        return
    data = base64.b64decode(block.group(2), validate=True)
    expected = ('neura-ui/1', config['image']['digest'], config['wasm']['digest'], path)
    prefix = b''.join(len(value.encode()).to_bytes(4, 'little') + value.encode() for value in expected)
    check(hashlib.sha256(data).hexdigest() == block.group(1) and data.startswith(prefix),
          f'the continuation matches the web image, runtime and route for {path}')


def rendered_pages(project, env):
    # No browser runtime is invoked here. The server runs the compiled
    # page to its initial UI commit with the request's typed location.
    shutil.copyfile(SOURCE / 'tests/project/render.nra', project / 'ui/main.nra')
    manifest = project / 'neura.toml'
    settings = read(manifest).replace('[targets.web]\n', '[targets.web]\nrouting = "history"\n')
    settings += '\n[targets.rendered]\nkind = "fullstack"\nweb = "web"\nserver = "server"\nrender = "server"\n'
    write(manifest, settings)
    out = project / 'dist/rendered'
    old = SCRATCH / 'incomplete-runtime'
    shutil.copytree(env['NEURA_WEB_RUNTIME'], old, ignore=shutil.ignore_patterns('early.js'))
    missing = run('build', '--target', 'rendered', '--update-lock', cwd=project, env=dict(env, NEURA_WEB_RUNTIME=str(old)))
    check(missing.returncode == 1 and '[E1031]' in missing.stderr and 'early.js' in missing.stderr,
          'diagnose an incomplete server-rendering runtime at the web target')
    built = run('build', '--target', 'rendered', '--update-lock', '--no-lift-hints', cwd=project, env=env)
    check(built.returncode == 0, 'build server-rendered typed pages without source metadata')
    if built.returncode:
        print(built.stdout + built.stderr)
        return
    for options in ([], ['--max-steps=10000']):
        port = free_port()
        host = subprocess.Popen([str(NEURA), 'run', str(out), '--', '--listen', f'127.0.0.1:{port}', *options],
                                stdout=subprocess.PIPE, stderr=subprocess.STDOUT)
        try:
            def get(path):
                request = urllib.request.Request(f'http://127.0.0.1:{port}' + path, headers={'Accept': 'text/html'})
                for _ in range(600):
                    if host.poll() is not None:
                        raise RuntimeError(host.stdout.read().decode(errors='replace'))
                    try:
                        with urllib.request.urlopen(request, timeout=3) as response:
                            return response.read().decode(), response.headers
                    except urllib.error.HTTPError:
                        raise
                    except OSError:
                        time.sleep(0.1)
                raise RuntimeError('rendering host did not listen')

            body, headers = get('/')
            if options:
                check(body == read(out / 'web/index.html'), 'the render budget falls back to client rendering')
                continue
            check('<div id="app" data-neura-ssr>' in body and '<h1>Welcome</h1>' in body and
                  'href="/items/a%2Fb?tab=stock"' in body and headers['Cache-Control'] == 'no-store' and
                  headers['Content-Security-Policy'].endswith("; frame-ancestors 'none'") and
                  headers['X-Frame-Options'] == 'DENY' and not headers.get('ETag'), 'the root renders with typed links')
            check_resume(body, '/')
            for path, text in [('/items/a%2Fb?tab=stock', '<h1>a/b</h1><p>stock</p>'),
                               ('/items/%3Cscript%3E?tab=hi%26bye', '<h1>&lt;script&gt;</h1><p>hi&amp;bye</p>'),
                               ('/items/%CE%BB', '<h1>λ</h1><p>Overview</p>'),
                               ('/items/%41', '<p>No such page</p>'), ('/absent', '<p>No such page</p>')]:
                body, _ = get(path)
                check_resume(body, path)
                check(text in body and body.count('data-neura-ssr') == 1, f'server renders {path} safely')
        finally:
            host.terminate()
            host.wait(timeout=30)


def main():
    shutil.rmtree(SCRATCH, ignore_errors=True)
    SCRATCH.mkdir(parents=True)
    env = dict(os.environ, NEURA_WEB_RUNTIME=str(runtime()))
    for template, targets in TARGETS.items():
        project = SCRATCH / f'{template}-app'
        result = run('new', project, '--template', template)
        check(result.returncode == 0 and (project / 'neura.toml').exists() and (project / 'neura.lock').exists(),
              f'neura new --template {template}')
        direct = SCRATCH / 'direct' / f'{template}-app'
        result = run(direct, '--template', template, tool='neura-new')
        check(result.returncode == 0 and tree(direct) == tree(project), f'neura-new --template {template} is the same')
        # Case 17: every target builds at once.
        for target in targets:
            if target == 'desktop' and not NATIVE:
                print(f'note: no native launcher in {NEURA.parent / "lib/neura/launchers"}; '
                      f'{template}: build --target desktop is not run')
                continue
            if target == 'desktop' and SANITIZED:
                print('note: under the sanitizers a desktop child exceeds W-1 (64 MiB), which only the unsanitized '
                      f'jobs check; {template}: build --target desktop is not run')
                continue
            result = run('build', '--target', target, cwd=project, env=env)
            check(result.returncode == 0, f'{template}: build --target {target}')
            if result.returncode != 0:
                print(result.stdout + result.stderr)
        check('dist/' in (project / '.gitignore').read_text(), f'{template}: dist/ is ignored')
        check((project / '.gitattributes').read_bytes() == b'* text=auto eol=lf\n',
              f'{template}: .gitattributes keeps the text files LF')

    # `neura check` inside a project finds the package's import roots, and refuses an import across packages that
    # the importer does not depend on (E1030, case 31), as `neura build --target` does.
    fullstack = SCRATCH / 'fullstack-app'
    result = run('check', 'ui/main.nra', cwd=fullstack)
    check(result.returncode == 0, 'neura check of a project file imports Contracts.Parts without -I')
    if result.returncode != 0:
        print(result.stdout + result.stderr)
    page = fullstack / 'ui/main.nra'
    original = read(page)
    import_line = original[:original.index('import Contracts.Parts as parts;')].count('\n') + 2
    write(page, original.replace('import Contracts.Parts as parts;',
                                 'import Contracts.Parts as parts;\nimport Server.Main as server;'))
    for args, what in ((['check', 'ui/main.nra'], 'neura check'), (['build', '--target', 'web'], 'neura build')):
        result = run(*args, cwd=fullstack, env=env)
        output = result.stdout + result.stderr
        check(result.returncode == 1 and f'ui/main.nra:{import_line}:1: error[E1030]' in output and "package 'server'" in output,
              f'{what}: the ui package importing Server.Main is E1030 at the import (case 31)')
        if '[E1030]' not in output:
            print(output)
    # Every import statement form names a module the check reads, with a comment between its words and with a
    # path over two lines.
    for form in ('import * from Server.Main;', 'import * // every export\n    from Server.Main;',
                 'import { main, // }\n    } from Server.Main;', 'import extensions from Server.Main;',
                 'import Server\n    .Main as server;', 'import Server // the package\n    .Main;'):
        write(page, original.replace('import Contracts.Parts as parts;', 'import Contracts.Parts as parts;\n' + form))
        result = run('check', 'ui/main.nra', cwd=fullstack)
        output = result.stdout + result.stderr
        check(result.returncode == 1 and f'ui/main.nra:{import_line}:1: error[E1030]' in output and "package 'server'" in output,
              f'neura check: {form!r} in the ui package is E1030 at the import')
        if '[E1030]' not in output:
            print(output)
    # A byte literal that holds a quote opens no string: the import after it on its line is still read.
    write(page, original.replace('import Contracts.Parts as parts;',
                                 'import Contracts.Parts as parts;\nlet quote = b\'"\'; import Server.Main as server;'))
    result = run('check', 'ui/main.nra', cwd=fullstack)
    output = result.stdout + result.stderr
    check(result.returncode == 1 and f'ui/main.nra:{import_line}:19: error[E1030]' in output and "package 'server'" in output,
          "neura check: an import after b'\"' on its line is E1030 at the import")
    if '[E1030]' not in output:
        print(output)
    # A quote in a template's text begins no literal: the import after it on its line is still read.
    write(page, original.replace('import Contracts.Parts as parts;',
                                 'import Contracts.Parts as parts;\n'
                                 'let note = html() { <p>don\'t</p> }; import Server.Main as server;'))
    result = run('check', 'ui/main.nra', cwd=fullstack)
    output = result.stdout + result.stderr
    check(result.returncode == 1 and f'ui/main.nra:{import_line}:37: error[E1030]' in output and "package 'server'" in output,
          "neura check: an import after don't in a template on its line is E1030 at the import")
    if '[E1030]' not in output:
        print(output)
    write(page, original)

    # A typed page opts into encoded URLs even when a stripped image is
    # built. The boot config cannot rely on source metadata in the image.
    write(page, original + '\nconst Address = enum (Item { slug: string });\n'
                           '.Route const Addresses = table(Address.Item => "/item/{slug}");\n')
    typed = SCRATCH / 'typed page'
    result = run('build', '--target', 'web', '--no-lift-hints', '--out', typed, cwd=fullstack, env=env)
    check(result.returncode == 0 and '"encodedRoutes":true' in read(typed / 'index.html'),
          'a stripped web build preserves already encoded typed URLs')
    if result.returncode:
        print(result.stdout + result.stderr)
    write(page, original)

    # Both sides build separately with the same output bytes and grants.
    bundle = fullstack / 'dist/fullstack'
    paired = json.loads((bundle / 'bundle.json').read_text())
    server = json.loads((fullstack / 'dist/server/bundle.json').read_text())
    web_pin = hashlib.sha256((bundle / 'web/bundle.json').read_bytes()).hexdigest()
    check(paired['kind'] == 'fullstack' and paired['ui'] == web_pin and
          paired['capabilities'] == server['capabilities'] and paired['image'] == server['image'],
          'a fullstack bundle pins the page and preserves only the server grants at the root')
    check(tree(bundle / 'web') == tree(fullstack / 'dist/web'),
          'the embedded web bundle is byte-identical to the separate web build')
    # The same origin serves the page and the shared contract.
    if SERVER_HOST:
        port = free_port()
        host = subprocess.Popen([str(NEURA), 'run', str(bundle), '--', '--listen',
                                 f'127.0.0.1:{port}'], stdout=subprocess.PIPE, stderr=subprocess.STDOUT)
        try:
            body = None
            for _ in range(600):
                try:
                    with urllib.request.urlopen(f'http://127.0.0.1:{port}/parts', timeout=2) as response:
                        body = response.read().decode()
                    break
                except OSError:
                    time.sleep(0.1)
            check(body == 'Bolt\nNut\nWasher\n', 'fullstack server lists the starting parts')
            with urllib.request.urlopen(f'http://127.0.0.1:{port}/', timeout=2) as response:
                check(response.read() == (bundle / 'web/index.html').read_bytes() and
                      response.headers['Content-Security-Policy'] ==
                      json.loads((bundle / 'web/bundle.json').read_text())['csp'] + "; frame-ancestors 'none'" and
                      response.headers['X-Frame-Options'] == 'DENY',
                      'the server sends the verified page and its policy on the same origin')
            for url in ('server.json', paired['image']['path'], '__neura/dev'):
                try:
                    urllib.request.urlopen(f'http://127.0.0.1:{port}/{url}', timeout=2)
                    status = 200
                except urllib.error.HTTPError as error:
                    status = error.code
                check(status == 404, f'the web mount does not expose /{url}')
            request = urllib.request.Request(f'http://127.0.0.1:{port}/parts?name=', method='POST')
            try:
                urllib.request.urlopen(request, timeout=2)
                status = 200
            except urllib.error.HTTPError as error:
                status = error.code
            check(status == 422, 'fullstack server rejects an empty name with the shared rule')
        finally:
            # On Windows this ends neura and, through their kill-on-close jobs, neura-run and the host.
            host.terminate()
            host.wait(timeout=30)
    else:
        print(f'note: neura-server-host{EXE} is not built here; the fullstack server is not run')

    if SERVER_HOST:
        denied = run('run', bundle, '--', '--web-dev')
        check(denied.returncode == 1 and 'development mode' in denied.stderr,
              'the operator cannot make a release mount into a dev mount')
    with (bundle / 'web/index.html').open('ab') as output:
        output.write(b'changed')
    refused = run('run', bundle)
    check(refused.returncode == 1 and '[E1029]' in refused.stderr and 'web/index.html' in refused.stderr,
          'a changed embedded web file is refused before the host runs')

    if SERVER_HOST:
        rendered_pages(fullstack, env)

    # Case 40: a directory that holds a file is refused, and nothing is written.
    occupied = SCRATCH / 'occupied'
    occupied.mkdir()
    (occupied / 'notes.txt').write_bytes(b'mine\n')
    result = run('new', occupied, '--template', 'web')
    check(result.returncode == 1 and 'not an empty directory' in result.stderr and tree(occupied) == {'notes.txt': b'mine\n'},
          'a directory holding a file is refused, nothing written')
    result = run('new', SCRATCH / 'other', '--template', 'mobile')
    check(result.returncode == 1 and 'unknown template' in result.stderr and not (SCRATCH / 'other').exists(),
          'an unknown template is refused')
    result = run('new', SCRATCH / 'Bad_Name', '--template', 'web')
    check(result.returncode == 1 and '--name' in result.stderr, 'a directory name that is not a project name asks for --name')
    result = run('new', SCRATCH / 'Bad_Name', '--template', 'web', '--name', 'good-name', '--id', 'org.example.good')
    check(result.returncode == 0 and 'id = "org.example.good"' in (SCRATCH / 'Bad_Name/neura.toml').read_text(),
          '--name and --id')

    # The reference application is the fullstack template named stock, without its lock.
    stock = SCRATCH / 'stock'
    run('new', stock, '--template', 'fullstack')
    generated = tree(stock)
    generated.pop('neura.lock')
    check(generated == tree(SOURCE / 'examples/apps/stock'), 'examples/apps/stock is `neura new stock --template fullstack`')

    if failures:
        print(f'{len(failures)} failed: {failures}')
        return 1
    shutil.rmtree(SCRATCH, ignore_errors=True)
    print('neura new: all checks passed')
    return 0


if __name__ == '__main__':
    sys.exit(main())
