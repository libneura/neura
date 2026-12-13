<!-- Generated from docs/apps/Projects.md by scripts/generate-wiki.py. Edit that file, not this one. -->
# Projects and bundles

[Wiki home](https://github.com/libneura/neura/wiki) · [Language overview](https://github.com/libneura/neura/wiki/Overview) · [Feature status and open decisions](https://github.com/libneura/neura/wiki/Status)

This page is the reference for Neura projects as implemented in 0.3.1: the manifest `neura.toml`, the lock `neura.lock`, the bundle each target builds to, and the commands that build, run, create, serve and package a project. The [project design](https://github.com/libneura/neura/blob/main/docs/design/Projects030.md) keeps the full rules, the rows not implemented yet, and the reasons.

A directory is a project when it holds `neura.toml`. Without one, every command behaves as in 0.2: a single-file `neura build app.nra -o app.nvr` is a single-file build even in a project directory.

## Creating a project

`neura new <directory> --template <name>` writes a project from a template of the SDK: `fullstack` (packages `contracts`, `ui`, `server` and `desktop`, with web, server, desktop and fullstack targets), `web`, `server` or `desktop` (a web target and the desktop target that embeds it). The directory must not exist or be empty; a directory that holds anything is refused and nothing is written. The project name is the directory's name unless `--name`, and the id `example.<name>` unless `--id`. The tool then writes `neura.lock`. The templates are installed in `share/neura/templates`; the output depends only on the template, the name, the id and the SDK version. `examples/apps/stock` is `neura new stock --template fullstack` without its lock. [Your first Neura project](FirstProject) walks through one.

## Packages and entries

A package is a source directory, `root`, with optional `assets` directories and `depends`. Modules follow files as everywhere in Neura, and the import root of a package is its root's parent: the package with `root = "ui"` holds the module `Ui.Main` in `ui/main.nra` and `Ui.Parts.List` in `ui/parts/list.nra`. A target's `entry` names a program module (`module:program.Entry` with `main`) of the target's package; a name with no file there is [E1024](https://github.com/libneura/neura/blob/main/docs/diagnostics/E1024.md).

```toml
schema = 1

[project]
name = "counter"
id = "example.counter"
version = "1.0.0"
language = "0.3"

[packages.ui]
root = "ui"
assets = ["ui/assets"]

[packages.server]
root = "server"

[targets.web]
kind = "web"
package = "ui"
entry = "Ui.Main"
styles = ["ui/base.css"]
capabilities = ["ui"]

[targets.server]
kind = "server"
package = "server"
entry = "Server.Main"
capabilities = ["http_server", "app", "sql"]
providers = ["sqlite"]

[targets.server.sql.main]
provider = "sqlite"
migrations = "server/migrations"
migrate = "on_start"

[targets.fullstack]
kind = "fullstack"
web = "web"
server = "server"
```

A `fullstack` target names one `web` target and one `server` target. The two references can point to targets
defined anywhere in the manifest. Each target keeps its own package, entry, origins, limits and capabilities.
The combined target takes those three keys and an optional `render` mode, `"client"` by default.
A missing reference or a reference to the wrong
kind is [E1023](https://github.com/libneura/neura/blob/main/docs/diagnostics/E1023.md).

The compiler is given the import roots of the target's package and of the packages it depends on. Because sibling packages share a parent, the build first follows the imports from the entry through the project's packages: an import of a module whose package is not the importer's own, not `Std` and not in its `depends` closure is [E1030](https://github.com/libneura/neura/blob/main/docs/diagnostics/E1030.md) at the import. This keeps server code out of a web bundle when `ui` does not depend on `server`.

`neura check` of a file inside a project, without `-I`, finds the nearest `neura.toml` above the file, checks the file with its package's import roots, and applies the same import rule.

## The lock

`neura.lock` records the language version, each external dependency's digest and the components each target resolves to: `browser-runtime` for a web target, `server-host` and each provider for a server target, `desktop-engine` and each provider for a desktop target. A fullstack target records the browser runtime, server host and the server's providers. `neura build` compares it with the project and changes nothing; a missing lock or a difference is [E1022](https://github.com/libneura/neura/blob/main/docs/diagnostics/E1022.md), and `neura build --update-lock` writes it. In 0.3.1 a component's version is the SDK's version (the desktop engine's is 45.3.3), and its digest is the SHA-256 of its kind, name and version (`neura-component-v1`), because target components carry no installed metadata yet; the files a bundle holds are pinned by the bundle itself. A lock therefore names the SDK it was written with: after an SDK update, `neura build` reports `E1022` until `neura build --update-lock` records the new versions. For this reason `examples/apps/stock` is committed without its lock.

## Building a target

```sh
neura build --project neura.toml --target web
neura build --target server            # neura.toml of the current directory
neura build --target desktop --out /tmp/desktop
neura build --target fullstack
```

`neura build` takes a project when it has `--project`, or `--target` without `--native` (where `--target` names a native triple). The bundle is written to `dist/<target>` of the project, or to `--out`. `--update-lock`, `--no-optimize` and `--no-lift-hints` apply; `--web-runtime <directory>` names the browser runtime. `--source-map` is refused for a project in 0.3.1. The image is compiled without a source map, with the source named relative to the project, so the same sources, manifest, lock and components give the same bundle bytes from any directory.

After compiling a web or server target, the build reads the image's host imports (a desktop target's native child is not checked). A service whose capability group the target does not list, or that its kind cannot have, is [E1027](https://github.com/libneura/neura/blob/main/docs/diagnostics/E1027.md) at the `entry`: a web target that reaches `neura.fs.*`, or a server that serves requests without listing `app`. The console, clock, entropy and process exit services are always available. A provider the SDK does not define or install is [E1031](https://github.com/libneura/neura/blob/main/docs/diagnostics/E1031.md). A file over `W-1` (64 MiB unless the target sets it) is [E1029](https://github.com/libneura/neura/blob/main/docs/diagnostics/E1029.md).

| Kind | Bundle |
| --- | --- |
| `web` | `index.html`, `app.<sha256>.nvr`, `nvm.<sha256>.wasm` and `.mjs`, the page modules of the browser runtime renamed by their digests, the manifest's `styles` and the stylesheets the build listed beside the image as `styles/<sha256>.css`, and every file of the package's asset roots as `assets/<sha256>.<extension>`. `index.html` links the stylesheets in order, carries the content-security policy (`connect-src`, `img-src` and `style-src` add the manifest's `connect`, `load` and `style` origins) and checks every module by its digest. Under `routing = "history"`, `404.html` is a copy of `index.html`. |
| `server` | `app.<sha256>.nvr`, `server.json` (the `listen`, `tls_listen` and `admin_listen` addresses, the configuration prefix and each SQL pool's provider, migrations and `migrate` mode), and each pool's migrations as `migrations/<pool>/NNNN_name.sql`, which keep their names because the host orders them by number. Since 0.3.1 a server target may have `[targets.server.origins]` with only `connect`: the `http` and `https` origins its `http_client` grant is limited to, `connect = []` for none; without the table the grant reaches every origin. |
| `fullstack` | The server bundle and a separately compiled web bundle in `web/`. The outer manifest pins the SHA-256 of `web/bundle.json` as `ui`. The host verifies the inner manifest, project id, development mode and listed files before serving the page. |
| `desktop` | The web bundle of its `ui` target, built first into `dist/<ui target>` and copied unchanged into `web/`; the native child, `bin/app-<sha256>`, built with `--native --deny-all --allow-clock` and the largest step limit, plus `--allow-http-client` for a target that declares `http_client` ([Desktop applications](Apps-Desktop#writing-the-native-child)), limited to the `http` and `https` origins of the target's `origins.connect` list, or of its `ui` target's when the desktop target has none, and to no origin when neither has one ([HTTP client origins](NVM#http-client-services)); `registry.json` of the manifest's `bridge.operations`; and `desktop.json`, the package description the desktop host reads. |

`tests/project/browser-check.py` (`project-web-browser`, registered when the build has the browser runtime) opens the `fullstack` template's page, built by `neura build --target web` and served from a deep path with `application/wasm` and with `application/octet-stream` for `nvm.wasm`, and from `neura dev`, in headless Chromium and Firefox.

The web target needs `nvm.wasm` and `nvm.mjs` beside the page modules. Server rendering also needs `early.js` to capture input during startup. The build looks in `--web-runtime`, then `NEURA_WEB_RUNTIME`, then `share/neura/web` of the installation. An SDK built with the browser runtime installs these files there. A missing runtime produces `E1031` with the directory searched.

## Compile-time inputs

The [compile-time libraries](https://github.com/libneura/neura/blob/main/docs/lang/Comptime.md#libraries) read the declared target name and kind and the options of the build. A default declares each option and sets its type. A target may override a default with a value of the same type. A command-line override takes precedence over both, for example `neura build --project neura.toml --target server --option tracing=true`. Option values may be booleans, signed 64-bit integers or strings.

```toml
[options]
tracing = false
batch = 32
label = "local"

[targets.server.options]
batch = 128

[comptime]
steps = 2000000
cells = 1000000
```

The optional `[comptime]` table sets positive evaluation budgets. An embedded file is resolved relative to its declaring source file. Both must lie inside the same project or source root after resolving symbolic links. Rebuild the declaring module when the file changes.

## bundle.json

Every bundle has `bundle.json` at its root: canonical JSON (sorted keys, no spaces, integers only) with `schema` (1), `kind`, `id`, `name`, `version`, `language`, `image` (`path` and `digest`), `files` (each `path`, `sha256`, `bytes`, `media_type` and `initial`), `requires`, `capabilities`, `origins`, `limits` and `contracts`; a web bundle adds `csp`, `routing` and `base`, a desktop bundle `ui`, the SHA-256 of the embedded web bundle's `bundle.json`, and a `neura dev` build `"dev": true`. It holds no time and no absolute path. The identity of a bundle is the SHA-256 of `bundle.json`, which `neura build` prints.

`requires` names the version of every host interface the bundle needs: `browser_adapter` and `ui_host` for a web bundle, `server_host` and `provider.<name>` for a server bundle, `desktop_host` and its providers for a desktop bundle. All are version 1 in 0.3.0. Since 0.3.1 a server or desktop bundle whose `http_client` grant has an origin list also requires `http_client_origins` 1 and lists the origins as `origins.connect`, so a host that cannot enforce the list refuses the bundle. A desktop bundle with `http_client` always has the list, empty when neither it nor its `ui` target lists `connect`. The requirement decides: a bundle that requires `http_client_origins` without an `origins.connect` list reaches no origin.

The build writes the bundle into a staging directory, verifies it as a host does, and only then moves it into place.

## Running a bundle

```sh
neura run dist/server -- --sql-pool main=sqlite:counter.db --config greeting=hi
neura run dist/fullstack -- --listen 127.0.0.1:8080
neura run dist/desktop
```

`neura run <directory>` verifies the bundle before anything runs: every file of the directory is listed and matches its size and digest, `bundle.json` is canonical, the schema and language are known, and every `requires` axis has the host's version. An extra, missing or changed file is refused with [E1029](https://github.com/libneura/neura/blob/main/docs/diagnostics/E1029.md) naming it, an unsupported interface with [E1031](https://github.com/libneura/neura/blob/main/docs/diagnostics/E1031.md) naming the axis and both versions, and a bundle built by `neura dev` with `E1029`.

A server bundle then runs under `neura-server-host`, beside `neura-run` or on `PATH`, in the foreground: it listens on the manifest's `listen` (127.0.0.1:8080 without one) unless the arguments after `--` give `--listen`, `--tls-listen` or `--no-http`; each pool's migrations and `migrate` mode are passed as configuration, and the `fs`, `net`, `http_client` and `env` groups as the host's `--allow-*` options; `http_client` carries the bundle's `origins.connect` list when the bundle requires `http_client_origins`. The pools' URLs and the rest of the configuration are the operator's, given after `--`. The operator can withdraw a scoped grant with `--deny-http-client` but cannot widen it: `--allow-http-client` in either form after `--` is refused before the host starts, since a plain one would lift the list and a listed one would add to it.

A fullstack bundle starts the server with the same options. The web mount exposes the page and its declared
assets alongside the API on one origin. History routing supports deep links. The server image, configuration
and migration files stay outside this mount. Arguments after `--` cannot substitute another page or enable the
development reload endpoint.

A desktop bundle runs under the pinned Electron 45.3.3 named by `NEURA_DESKTOP_ENGINE`. The installed engine is `lib/neura/desktop/electron/electron` on Linux and `lib/neura/desktop/electron/electron.exe` on Windows. The desktop host's `main.js` loads the bundle as a package directory from `share/neura/hosts/desktop`, or from `NEURA_DESKTOP_HOST` when set. The `desktop` capability grants the clipboard services.

A web bundle is not runnable: `neura run` names `neura dev` and a static file host instead.

## Server rendering

Set `render = "server"` under `[targets.fullstack]` to render the first HTML on the server. Use
`routing = "history"` on the web target to pass a deep link and its query to the renderer. A URL fragment
stays in the browser, so the server starts hash-routed pages at `/`.

A fresh worker process runs the verified **web image** to its first `#app` commit. Its NVM answers
only the UI and history calls needed for that frame. The page has no access to the server's configuration,
authentication state, SQL pools, filesystem or network. Keep secrets out of the web image and the URL.
All state sent to the browser is visible to the reader.

For a single root with no concurrent work, the host sends escaped HTML and a non-executable, base64-encoded
data block. It contains the templates, first commit and suspended execution, including component identities,
signal values, dependencies and handlers. The browser checks the block's SHA-256 checksum, version, route
and image and WebAssembly digests. The checksum detects corruption. As with the page itself, the serving
origin must be trusted.

The renderer and browser derive the allowed object layouts from the verified image, following calls and
branches from the entry point up to the first UI commit. Dynamic objects must have a matching allocation
site and storage class (heap or region). This permits mutable UI classes that cannot cross task boundaries.
The check limits possible layouts, not which branch a specific run took.

The browser validates the first commit and compares the complete tree with the document. It adopts matching
nodes, preserves edits and autofill, and attaches listeners. An integrity-checked script runs before
the browser parses the form and queues up to 256 input, change, click, double-click, submit and keyboard
events during loading. It honors the initial handlers' default-prevention flags. Only adopted nodes receive their queued events.
If the document differs, the adapter builds the tree from the validated commit instead. Execution continues
after the commit, so initialization and the first view do not run again. Inspect
`document.documentElement.dataset.neuraHydration` for `resumed` or `client`.

An incompatible, malformed or stale block, including a different hash route, starts a fresh browser
execution. The host also falls back to client rendering if it encounters unsupported markup such as SVG,
inline style variables or media sources, an I/O request before the first commit, concurrent tasks,
retained aliases to storage, a trap or a resource limit. The decoded data block is at most 4 MiB.
Server-rendered responses have the page's content security policy and `Cache-Control: no-store`.

## Developing

```sh
neura dev --target web               # http://127.0.0.1:4310/
neura dev --target server --port 9000 -- --config greeting=hi
neura dev --target fullstack --port 9000
```

`neura dev [--project <manifest>] --target <name> [--port <n>] [-- host arguments]` builds the target into `dist/dev/<target>`, marked `"dev": true`, runs it and rebuilds when a file it reads changes, in the foreground. It writes `neura.lock` only when there is none. A watcher compares the SHA-256 of the manifest, the lock, every package's source and asset files and the targets' stylesheets, icons and migrations every 250 ms; other files of the project, such as `dist/` and logs, are not watched. A build that fails is reported and the last good bundle stays in use.

| Kind | What runs |
| --- | --- |
| `web` | A static HTTP server on `127.0.0.1`, port 4310 unless `--port` (`--port 0` lets the system choose; a busy port is an error before anything is built). The bundle carries `neura-dev.js`, which polls `/__neura/dev`: after a build the page reloads, or, when only stylesheet files changed, the links are replaced in place in their order. The state of the running program is not kept. Under history routing every application path is the page. Only a request whose one `Host` is `127.0.0.1`, `localhost` or `[::1]` with the server's port is answered; another is 421, so a page on another name that resolves to the loopback address (DNS rebinding) reads nothing. |
| `server` | `neura-server-host` with the bundle, as `neura run` starts it; `--port` listens on `127.0.0.1:<port>`, and the arguments after `--` go to the host. It is restarted after each build. |
| `fullstack` | The server host runs the API and the web mount together. `--port` sets the loopback port. With `--port 0` the chosen port stays the same across rebuilds. The page polls `/__neura/dev` and reloads when either the page bundle digest or the server image digest changes. Both halves rebuild and restart together. |
| `desktop` | The desktop host with the bundle, as `neura run` starts it, restarted after each build. The embedded web bundle is not marked `dev`. |

`neura dev` stops on an interrupt, a hangup (closing its terminal), a termination request, or the end of its standard input. On POSIX it stops each host group with `SIGTERM` and, after two seconds, `SIGKILL`. On Windows it sends Ctrl+Break to the host group and ends its Job Object to reap descendants. It cleans up the old host when it restarts and when it stops. `neura run` also uses a Windows Job Object for the desktop host. `neura run` and `neura package` refuse a bundle marked `dev` (`E1029`).

## Packaging

```sh
neura package --target server
neura package --target fullstack --format standalone -o dist/counter
neura package --target desktop --format deb
```

`neura package [--project <manifest>] --target <name> [--format <format>] [--bundle <directory>] [-o <file>]` wraps a target's built bundle, `dist/<target>` unless `--bundle`, for delivery; build it first with `neura build`. The bundle is verified as a host would before anything is copied, and a bundle built by `neura dev` is refused (`E1029`). The lock is compared as by `neura build`. The command prints the package's SHA-256, the bundle's identity, and that the package is unsigned.

By default a server or fullstack target gives `dist/<name>-<version>-<target>.tar.gz` holding `<name>-<version>/bundle/`, `bin/neura-run`, `bin/neura-server-host`, `lib/neura/libneura-core-<version>` (which holds the SQL and TLS providers) and `run`, a shell script that runs `neura-run run bundle -- "$@"`: the bundle is verified at every start, and the arguments go to the server host. Entries are sorted, owned by 0:0 and dated at `SOURCE_DATE_EPOCH` (default 0), and the gzip stream records no name or time and stores the data uncompressed, so the same bundle and tools give the same bytes.

For a server or fullstack target, `--format standalone` writes one executable for the packaging host's
platform. It contains the verified bundle, the runner, server host and core library. For example, run
`dist/counter --listen 127.0.0.1:9000`. The executable checks the SHA-256 of its payload and unpacks the files
into a private directory below the system temporary directory. The temporary filesystem must have room for
the unpacked files and allow execution. The runner verifies the bundle before launching the server. The
launcher removes the private directory when the server exits. Use an external path for persistent databases.
The installation directory can be read-only. The program needs no SDK, source tree, Python, shell or archive
utility. On Linux, package with the release SDK or a build configured with `-DNEURA_PORTABLE_RELEASE=ON`
to include libffi and the C++ runtime.

On POSIX, send the launcher `SIGHUP` to reload TLS files and `SIGTERM` or `SIGINT` to drain and exit. On
Windows, use Ctrl+C or Ctrl+Break to drain. The launcher waits for the host to finish its configured drain
before removing the extracted files. See [standalone verification](ContinuousIntegration#standalone-deployment)
for the deployment checks.

A desktop target gives a `.zip` on Windows, or a `.tar.gz` or `.deb` on Linux, through the [desktop packager](Apps-Desktop#packages). Windows defaults to ZIP. Linux uses `--format` or the first of the target's `packaging.formats`. Packaging needs the target's `packaging.icon` (a 1,024-pixel PNG) and the pinned Electron 45.3.3 named by `NEURA_DESKTOP_ENGINE`. A web target is delivered as its directory.

`E1033` reports unsupported formats such as `.dmg` and `.msix`, `--sign`, a web target, a target without a built bundle, and a desktop target without its icon or engine. Server packages use `.zip` on Windows and `.tar.gz` on Linux. `--report` is not implemented.
