<!-- Generated from docs/runtime/ServerHost.md by scripts/generate-wiki.py. Edit that file, not this one. -->
# Server host

[Wiki home](https://github.com/libneura/neura/wiki) · [Language overview](https://github.com/libneura/neura/wiki/Overview) · [Feature status and open decisions](https://github.com/libneura/neura/wiki/Status)

`neura-server-host` serves a Neura server image over HTTP/1.1, HTTPS and, in builds with it, HTTP/2 ([below](#http2)). It owns the listeners, TLS and the HTTP wire. By default each API request runs in a fresh worker process. An opt-in mode reuses the process with a fresh NVM for every request, giving up per-request process isolation ([below](#reusing-worker-processes)). With `--web-render`, [first pages](#hosting-a-web-bundle) run in separate, one-shot render workers. The host runs no application code. Nothing a program holds in its NVM survives between requests; data that must outlive a request belongs in a file or a database the program reaches through its host services. The contract is [the backend design note](https://github.com/libneura/neura/blob/main/docs/design/Backend030.md); this page describes what the 0.3.1 host does.

The host is built on POSIX systems and Windows. The Linux and macOS [release archives](#release-archives) have HTTPS, HTTP/2 and the PostgreSQL provider. A POSIX source build needs `-DNEURA_ENABLE_SERVER_TLS=ON` and the static OpenSSL 4.1 archives from the [server component lock](https://github.com/libneura/neura/blob/main/packaging/server-components.lock.toml) for HTTPS. HTTP/2 also needs `-DNEURA_ENABLE_SERVER_HTTP2=ON` and `-DNEURA_NGHTTP2_ROOT=<prefix>` for the pinned static nghttp2. The Windows archives link the same OpenSSL and nghttp2 and serve HTTPS, HTTP/2 and `--h2c`; PostgreSQL is a Windows limit of 0.3.1, and a Windows build has no provider for a `postgresql://` pool.

## A server image

A server image is an ordinary program whose `main` calls `Std.App.run` with its `serve` function. `serve` receives a `Context` and hands a handler to `context.serve`, which receives the request the host assigned, calls the handler, and sends the response.

<!-- example: check -->
```neura
import Std.App as app;
import Std.Program as program;
import * from Std.Core.Result;
import * from Std.Core.Unit;

let Hello = module:program.Entry (
    export let main = func(args: string[]) -> program.ExitCode => app.run(serve);

    let serve = func(context: app.Context) -> Result<Unit> =>
        context.serve(app.handler_of(new func(request: app.Request) -> Result<app.Response> =>
            Result<app.Response>.Ok(app.text(200, "hello from " + request.path + "\n"))));
);
```

```text
neura serve hello.nra
curl http://127.0.0.1:8080/parts
```

`neura serve` builds the program beside its source (`hello.nvr`) and replaces itself with `neura-server-host`, found beside `neura-run`, which serves the command, or else on `PATH`, listening on `127.0.0.1:8080` unless a `--listen` or `--tls-listen` is given. It passes every other option to the host, and also takes a built image: `neura serve hello.nvr --listen 0.0.0.0:80 --max-workers 16`. Use `neura run dist/server` for a project bundle. The two-step form is the same:

```text
neura build hello.nra -o hello.nvr
neura-server-host --listen 127.0.0.1:8080 hello.nvr
```

`examples/server/hello-server.nra` adds a configuration value, a POST that echoes its body, a handler error and a trap.

| `Std.App` | Meaning |
| --- | --- |
| `run(serve)` | Builds the context, calls `serve`, and returns `Ok` or, after logging the error, `Failure` |
| `Context.serve(handler)` | Receives the assigned request, reads its whole body, calls `handler.handle`, sends the response. A handler `Err` is answered with 500 and `{"error":"internal"}` and logged with the request identifier. Fails when there is no assigned request, as under `neura run` |
| `Context.serve_streamed(handler)` | The same, but calls a `StreamingHandler` at once with an empty `Request.body` and a `BodyReader`, so a large upload is read as it arrives. What the handler leaves unread is discarded |
| `Context.config(key)` | A configuration value of the host, or `None` |
| `Context.sql_pool(name)` | The host's [SQL pool](Sql) of that name; the host owns the connections and rolls back and returns what a request leaves open |
| `Context.log(level, message)` | A JSON log record with the request identifier |
| `Context.count(name, amount)`, `Context.gauge(name, value)` | Add to a counter or set a gauge of the host, shown on the admin listener's `/metrics` |
| `Request` | `method`, `target`, `path`, `query`, `headers` (lowercase names, arrival order), `body` (complete under `serve`), `client`, `scheme`, `request_id`; `header(name)`, `body_text()` |
| `Response` | `new Response(status, headers, body)`, `with_header`; `text`, `html`, `json` (status and text), `empty(status)` |
| `stream(status, headers, producer)`, `Response.with_stream(producer)` | A response whose body `producer` writes through a `BodyWriter` while the client receives it |
| `BodyReader` | `read(max)` (empty at the end), `read_all()` |
| `BodyWriter` | `write(bytes)`, `write_text(text)`: each is sent at once as one chunk, and waits while the client is slow |
| `Handler`, `handler_of(function)`; `StreamingHandler`, `streaming_handler_of(function)` | The interfaces `serve` and `serve_streamed` call; a router implements `Handler` |

The host writes `Content-Length`, `Transfer-Encoding` and `Connection` itself and ignores those fields in a response. A complete body is sent with `Content-Length`; a streamed one with chunked transfer coding, each `write` as one chunk. A `HEAD` request reaches the handler as `HEAD`; the host sends the head of its response without the body. A generated `HEAD` endpoint copies its whole JSON result, percent-encoded, into the `Neura-Result` response header: S-5-like limits of clients and proxies bound it, and proxies and access logs may record it, so keep such a result small and free of private data. A `GET` or `HEAD` request's SQL connections are read-only ([Sql](Sql#read-only-requests)).

<!-- example: check -->
```neura
import Std.App as app;
import Std.Program as program;
import * from Std.Core.Result;
import * from Std.Core.Unit;

let Events = module:program.Entry (
    export let main = func(args: string[]) -> program.ExitCode => app.run(serve);

    let serve = func(context: app.Context) -> Result<Unit> =>
        context.serve(app.handler_of(new func(request: app.Request) -> Result<app.Response> => events()));

    /// @brief Three server-sent events, each sent as soon as it is written.
    let events = func -> Result<app.Response> {
        last fields: List<(string, string)> = new;
        fields.append(("Content-Type", "text/event-stream"));
        fields.append(("Cache-Control", "no-store"));
        return Result<app.Response>.Ok(app.stream(200, fields, new func(writer: app.BodyWriter) -> Result<Unit> {
            for (let n = 1; n <= 3; n++) {
                match (writer.write_text("data: event " + n.to_string() + "\n\n")) {
                    Result.Err(problem) => {
                        return Result<Unit>.Err(problem);
                    },
                    Result.Ok(_) => {},
                }
            }
            return Result<Unit>.Ok(Unit.Value);
        }));
    };
);
```

## Running the host

```text
neura-server-host [options] <image.nvr>
```

| Option | Meaning | Default |
| --- | --- | --- |
| `--listen <address>:<port>` | A plain HTTP listener on a numeric IPv4 or IPv6 address; port 0 asks for a free one. Repeatable | |
| `--local-hosts` | Answer only requests whose `Host` is `127.0.0.1`, `localhost` or `[::1]` with the port of one of the listeners; others get 421. `neura dev` passes it ([Origins](#origins-and-host-names)) | off |
| `--web-bundle <directory>` | Serve a verified web bundle on the same origin | |
| `--web-render` | Enable [server rendering](Apps-Projects#server-rendering) of the first `#app` commit | off |
| `--web-digest <sha256>` | Require this exact web manifest digest | |
| `--web-dev` | Allow a development bundle during a local development session | off |
| `--tls-listen <address>:<port>` | An HTTPS listener (TLS 1.2 and 1.3). Repeatable | |
| `--cert <file>`, `--key <file>` | PEM certificate chain and private key for the TLS listeners. A missing file or a key that does not match fails the start | |
| `--no-http2` | TLS listeners offer only `http/1.1` by ALPN (builds with HTTP/2, below) | `h2` and `http/1.1` |
| `--h2c` | Plain listeners also accept HTTP/2 with prior knowledge (builds with HTTP/2) | off |
| `--max-streams N` | S-14, concurrent HTTP/2 streams on one connection (1 to 1,000) | 100 |
| `--config <key>=<value>` | A configuration value. Repeatable | |
| `--config-file <file>` | `key=value` lines; `#` starts a comment | |
| `--config-env-prefix <prefix>` | The environment variable `<prefix><key>` overrides the file and `--config` | |
| `--max-workers N` | S-1, requests executing at once (1 to 1,024). A slot is held until the host reaps the worker or returns it to the ready queue | 8 |
| `--ready-workers N` | S-2, workers started ahead with a verified image, also the idle pool limit when reusing workers (0 to 64) | 2 |
| `--max-queue N` | S-3, requests waiting for a worker; beyond it, 503 with `Retry-After: 1`. With 0, a request that follows a response at once can find the slot still held by the exiting worker and be refused | 64 |
| `--max-connections N` | S-4, open connections | 1,024 |
| `--max-head-bytes N` | S-5, request line and fields; beyond it, 431 | 16,384 |
| `--max-body-bytes N` | S-6, request body after decoding; beyond it, 413 | 1,048,576 |
| `--max-response-bytes N` | S-7, a complete (buffered) response body; beyond it, 500. A streamed body is not buffered and not counted | 8,388,608 |
| `--body-idle-timeout SECONDS` | S-15, the longest wait for a request body byte (1 to 3,600); past it, 408 and the connection closes | 10 |
| `--min-body-rate BYTES` | S-15, the slowest request body: once a body has waited the idle timeout in all, it must have sent this many bytes per second of waiting; below it, 408. 0 turns the rate off | 1,024 |
| `--max-client-workers N` | S-16, the S-1 slots requests from one client address may hold (1 to 1,024); its other requests wait in S-3 | half of S-1, rounded up |
| `--request-timeout SECONDS` | S-8, from the end of the request head to the last byte of the response; beyond it the worker is killed, and the answer is 504 if nothing was sent, or the connection is closed | 30 |
| `--drain-timeout SECONDS` | S-12, how long a drain waits for requests in flight | 30 |
| `--max-steps N` | NVM steps one request's execution may take (1 to 2^62); past it the execution traps and the answer is 500 | 100,000,000 |
| `--scheduler auto\|reference\|parallel` | Select the [task scheduler](NVM#the-scheduler) once when the host loads the handler image. Explicit `--worker-jit=auto` or `on` keeps auto on reference. | `auto`, or `parallel` for `--service-mode=multicore` |
| `--scheduler-workers N` | Threads per parallel execution, from 1 to 1,024. Independent of request process count. | available CPUs |
| `--worker-tier 0\|1\|2`, `--worker-jit off\|on\|auto` | The highest execution tier and the native compilation of each worker, as `neura run --tier` and `--jit` | 2, auto |
| `--worker-requests N` | Maximum assignments per worker process (1 to 1,000,000). A value above one needs a nonzero `--ready-workers`, and gives up per-request process isolation ([below](#reusing-worker-processes)) | 1 |
| `--in-process-executors N\|auto` | Linux, with `--isolation=in-process`: serve plain HTTP/1.1 connections from N event loops instead of one thread per connection ([below](#event-loops)); `auto` is one per CPU, and more than S-1 are not used | 0, off |
| `--worker-start zygote\|exec` | How workers start (below): forked from a zygote that loaded the image once, or each with `exec` | `zygote` on Linux, `exec` elsewhere |
| `--admin-listen <address>:<port>` | The admin listener (below). Repeatable; give it a loopback address | none |
| `--allow-fs[=prefix,...]`, `--allow-net`, `--allow-http-client[=origin,...]`, `--deny-http-client`, `--allow-env` | Grant the workers the named group. With `--allow-env` a worker's environment is the host's without its secrets ([Worker environment](#worker-environment)). HTTP client access enables outgoing `neura.http.fetch` requests, to the listed origins only when a list is given ([HTTP client origins](NVM#http-client-services)) | denied |
| `--record-dir <directory>` | Record each request's host requests to `<request id>.trace` | |
| `--no-startup-check` | Listen without running the startup check | |
| `--sql-pool <name>=<url>` | An SQL pool for `Std.Data.Sql`: `sqlite:<path>`, `sqlite::memory:`, or a `postgresql://` URL without a password. Its settings and password are `sql.<name>.*` configuration keys ([SQL](Sql#configuring-pools)). Repeatable | |

The host prints one `admin on` line per admin listener, one `listening on` line per listener, and then `ready` on standard output.

A request's SQL statements are held to the [SQL memory bounds](Sql#memory-bounds): one value is bounded by what the worker channel carries, SQLite's memory by `sql.memory_bytes` shared by every pool of the host, and one PostgreSQL row is not bounded, so size `sql.memory_bytes` and the PostgreSQL pools for workers that run code you do not trust.

`neura-server-host migrate [options] <image.nvr>` applies the pending [migrations](Sql#migrations) of the configured pools and exits without listening. Before a host listens, it opens one connection of each pool and checks its migrations: with `sql.<name>.migrate=on_start` it applies them, and otherwise it refuses to start while any is pending.

Before it listens, the host runs one worker with a *startup check*: `Context.serve` answers it with 204 without calling the handler. If `serve` fails or the worker does not exit with status 0, the host does not listen and exits with status 1. A worker that is still running five seconds after its answer is killed, and the check fails.

## Hosting a web bundle

Running a `fullstack` bundle selects its embedded web directory and pins the web manifest digest. You can also use `--web-bundle` with a standalone server image. The host verifies the web bundle and its requirements at startup. It only serves files listed in the manifest and checks their length and digest again when reading them. The page gets the bundle's content security policy as a header, with `frame-ancestors 'none'` added (a `<meta>` policy cannot carry it), and `X-Frame-Options: DENY`: no other site can frame it. A bundle whose own policy has a `frame-ancestors` directive is refused (E1029), because a browser obeys only the first one and then ignores `X-Frame-Options`. A file answer carries its SHA-256 as `ETag`, and a request whose `If-None-Match` names it gets 304; a page the host may render is never answered 304. A path under the base's `api/` is never a file, so a manifest entry there cannot shadow an endpoint.

Bodyless `GET` and `HEAD` requests within the web base can read these files. A request with `Neura-Version` always goes to the server image. For history routing, an unmatched browser navigation receives the page if the server answered 404. API, asset and development paths and malformed paths are excluded from history fallback. A dotted route needs an explicit HTML or navigation request. A development bundle requires `--web-dev` and exposes the reload version at `/__neura/dev`.

With `--web-render`, each eligible navigation starts a fresh `--render-worker` process. The host passes
the verified public web image, route, routing mode and step limit over a private socket. The worker has no
inherited environment, request headers, configuration, listener, SQL channel, session store or TLS key.
It runs as the host's user, with [process confinement](#process-confinement). Keep secrets out of the
public image and URL.

On Linux x86-64 and little-endian AArch64 the worker installs a seccomp allowlist after receiving its
input but before decoding or running the web image. It permits memory management without executable
mappings, clock reads, synchronization, exit, polling and sending on the existing reply socket. It
cannot open files, create sockets, execute another program or inspect another process. If the filter
cannot be installed, including on unsupported Linux architectures, the host serves the static page.
On other operating systems the worker has process isolation and a provider-free VM, **not** an OS
sandbox. The host's own bundle verification is outside this filter.

The worker can open the `#app` root, register templates, read the route, format links and submit one
initial commit. It has no providers. The host validates the commit operations and escapes the HTML itself;
it never inserts HTML supplied by the worker. A worker failure, unsupported call, timeout or oversized
result falls back to the static page. Renders are not cached. Scripts and styles retain their verified digests.

Limits include the smaller of `--max-steps` and 10 million steps, 256 tasks, 4,194,304 heap cells,
1,048,576 stack cells, a one-second deadline checked between execution slices, and a three-second budget
for worker communication and exit. The continuation is bounded to 4 MiB before base64 encoding, and the
response limit still applies. At most two navigations render at once, apart from the S-1 worker slots;
another gets the page as built without waiting.

## Worker start

A worker gets a verified image in one of two ways.

- **zygote** (Linux): at startup the host starts one helper process, the zygote (`neura-zygote` in `ps`), which reads the image, computes its SHA-256, loads it and verifies it once, and then waits. For each worker the host passes it the worker's end of a new channel and the zygote forks; the fork is made with `CLONE_PARENT`, so the worker is a child of the host, which waits for it, limits it and kills it like any other worker. The zygote has one thread, runs no Neura code and holds no request data, so a forked worker starts in the same state a worker started with `exec` reaches after its verification, with one addition: before it reports the image loaded, the zygote proves the image's hinted blocks for tier 1 (it starts no proof after 200 ms), and its workers inherit those proofs instead of making them again on every request. The proofs depend on the image alone; a block the zygote did not reach is proved by the worker that runs it, as with `exec`, so the time allowed changes how fast a worker runs and never what it does. With the proofs the zygote decodes the plan of every block (which tier evaluates it, and where its inputs and wires are), from the image and the proofs alone. A one-shot worker's run takes these plans instead of decoding each block on its first visit, and writes what it learns into them in its own copy-on-write pages, so neither the zygote nor another worker sees it. The plans serve one run in a process: a reusable worker, a worker started with `exec` and an in-process request decode their own. With `--worker-requests` above one the zygote prepares none, and when it cannot prepare them it says so on standard error and its workers decode their own. A zygote that ends is replaced, up to three times; after that, or when one cannot start, the host starts workers with `exec` and logs it. Where the kernel offers transparent huge pages of 2 MiB, the zygote moves the whole 2 MiB pages of its code and of the constants that need no relocation into anonymous huge pages, at the same addresses and read-only, so that its workers start with them mapped instead of faulting them in from the files. The zygote holds these copies as memory of its own, once for all its workers. On x86-64 Linux the build lays `libneura-core` out for this ([`cmake/huge-segments.ld`](https://github.com/libneura/neura/blob/main/cmake/huge-segments.ld)); the alignment the library asks the loader for, and so the randomization of its address, is unchanged. Those pages have no file name in `/proc/PID/maps`; `NEURA_ZYGOTE_FILE_CODE=1` keeps the files mapped, for a profiler.
- **exec**: each worker is `neura-server-host --worker` started with `posix_spawn` on POSIX or `CreateProcessW` on Windows. It reads, hashes, loads and verifies the image itself. On Windows the host puts the workers in a job object that ends them when the host closes.

The zygote also makes the services of a one-shot worker's run and binds the image's imports to them, so that each worker finds them made. They hold nothing of a request and no open file, socket, exchange or thread, and each worker has its own copy from the fork on. A worker makes them itself after the fork when it serves several requests or records them, when `--allow-fs` names prefixes (which are resolved at that moment, so that a link that changes counts for the next worker), and when making them in the zygote fails; it then reports the failure as an `exec` worker does.

Forked workers share the zygote's address-space layout: address-space layout randomization differs between the host and its workers, but not from one worker to the next. A program that must not share its layout with other requests' workers runs with `--worker-start exec`.

A one-shot worker forked by the zygote takes its allocations from a 4 MiB region that ends with it: a freed block serves the same thread's next allocation of its size, and nothing goes back to the system before the worker ends. Blocks of 128 KiB and more, and what does not fit, come from the C library. A busy worker can so hold up to about 4 MiB more memory than without the region (a request that compiles native code allocates and frees far more than that): count it, times `--max-workers`, against a memory limit of the host's container. Only the zygote's one-shot workers have the region, ready ones (S-2) and one serving the startup check included. Reusable workers, `exec` workers (`--worker-start exec`, systems other than Linux, and the fallback when no zygote starts), requests served in process, sanitizer builds and builds without glibc use the C library's allocator, and so does every worker of a host under a data or address-space limit (`ulimit -d`, `ulimit -v`), against which the region would count in full. `NEURA_WORKER_ARENA=off` turns the region off, `=report` has each worker say what it took, and `NEURA_WORKER_ARENA_BYTES` sets its size.

A worker holds its S-1 slot until it is reaped or safely returned to S-2, so the host's workers, exited or not, never outnumber S-1 plus S-2, and with the zygote the host's process tree never exceeds S-1 + S-2 + 2 processes. The host learns that a worker exited from its `pidfd` (Linux 5.3 and later; elsewhere it looks every 2 ms).

### Reusing worker processes

With `--worker-requests N` above one the host prewarms S-2 workers once and starts replacements on demand. The worker shares the immutable verified image. Each assignment gets its own NVM, tier cache, bindings, service providers, request buffers and SQL leases. A Linux zygote worker initializes the new cache with the image's decoded hints and the immutable blocks proved before the fork. Compilation counters, dispatch choices and generated programs start fresh for every assignment. Each stream holds its worker until it finishes or reaches the request deadline. The startup check always uses a dedicated process.

Reuse trades away per-request process isolation. No proof covers the reset: the guarantee is that the runtime
creates all of that state per assignment and destroys it before the worker acknowledges the next `Hello`, and the
tests that run requests in sequence through one process. A runtime defect that corrupts process memory (outside
the NVM's own checks) can reach the next request in the same process; with one request per worker it cannot.
Native code is always denied to workers ([Process confinement](#process-confinement)); the host has no FFI grant, so no foreign library keeps state across
assignments.

The host returns a process to S-2 only after the request and response have ended, all calls have answers, the host has released the SQL leases and the worker has completed a fresh `Hello` exchange. The worker acknowledges that exchange only after a successful run and destruction of the execution state. Unread frames, a trap, a missed deadline, cancellation or a protocol failure prevent reuse. The worker also exits at its assignment limit or when the ready queue is full. The counter `neura_worker_resets_total` counts returns to the ready queue.

This mode preserves process identity and address-space layout. Use the default of one request per worker when separate operating-system processes are required.

A reused worker's response frames carry no request identifier either. What keeps a response with its request:
the host reads the channel only during an exchange, ends the exchange at the worker's `Done`, and returns the
process to the ready queue only after the renewed `Hello`, which the worker sends after its run has ended; the
channel's frame checks refuse a second Head or Done within an exchange. When it takes a ready worker, the host
polls its channel once: a worker whose channel is readable then (it sent something after its `Hello`) is
discarded. A frame a defective worker writes after that check would be read as the start of the next request's
response; with one request per worker no such frame can reach another request.

### In-process execution on Linux

The experimental `--isolation=in-process` mode keeps a separate execution and service state for each request. An execution that ended normally may be reset for the next request of the same image: its heap, globals, handles, storage regions, counts and limits start again as in a new one, and what stays is the memory and the plans by which blocks of the image run. For an image with tasks the scheduler starts over too, without the tasks, channels, guards, timers and deadlines of the last request and with all its counts as in a new one; its execution may be reset only when no task but the root is left, no scope is open, and no host request is under way or has an answer that was not taken. An execution that trapped, was cut short, collected, freed an object or registered soft or retained storage is discarded, and so is one whose region cells or handles went past the first collection window, so that no kept state holds the heap of a large request. The process still keeps part of the memory of discarded states, because the C library's allocator does not return all of it to the system: in a measurement with 8 slots and three event loops, in which 9% of the requests trapped, collected or used large regions, the resident memory of the process leveled off at about 110 MB, against 32 MB with small requests alone. With tasks, plan for more: about 190 MB for 57 slots and two event loops under a mixed load with small answers. After answers of about 1 MB the allocator can keep several megabytes for each slot; where that matters, start the host with `MALLOC_MMAP_THRESHOLD_=131072` in its environment, which makes glibc return such memory at once. It checks cancellation and elapsed time at execution checkpoints and before host effects. Process isolation remains the default. A handler writes to its client itself: one that sends a large response before it reads a large body and a client that sends the whole body before it reads wait for each other until S-8, which does not happen with a worker process.

A request leases a runner slot for its run: the service registry, the image's bindings and an initialized NVM. At most S-1 slots exist, whatever the number of connections, and requests of different clients use the same slot one after another. A thread leases the slot it returned last, whose state is still in its processor's caches, else another free one; a slot is built only when none is free. Between them the host ends the run (open files, sockets, secrets and modules), detaches the request's exchanges and resets the heap, globals and counters. A slot is kept only when its run ended normally. One whose run was ended by a trap, the step limit or the request's deadline, or that threw, is destroyed; a run that ends normally although its deadline has passed keeps its slot. No proof covers the reset, and slots share one address space: use process isolation where that matters. `/metrics` counts the slots as `neura_inproc_runner_slots_built` and `neura_inproc_runner_slots_busy`.

#### Event loops

By default each connection has a thread, which sleeps and wakes once per request. With `--in-process-executors` a plain HTTP/1.1 connection belongs to one of N event loops. The loop's thread waits for all its connections at once and runs a request to the end of its response before the next. HTTPS connections, and every connection under `--h2c`, keep a thread each.

One request does not hold up the others of its loop:

- Before a wait (a request body that has not arrived, a client that does not read, a commit or a write on an SQLite pool, a new connection to a PostgreSQL server, a sleep, a file or network service), its thread hands the loop to another thread and goes on with that request alone. A request of the parallel scheduler, with `--record-dir`, or of an image whose services have background work does so before it runs.
- On x86-64, when a PostgreSQL pool is configured or the image has tasks, each request runs on a stack of its own. While it waits for the server's answer or for a free connection of a pool, or while all its tasks wait and only for timers and for HTTP client exchanges without a thread (plain HTTP to a numeric address or `localhost`), it leaves its thread: the loop waits for that with everything else, serves other requests meanwhile, and wakes no thread. On other processors, and after another wait has handed the loop over, such a wait hands the loop over or keeps the request's thread like the waits above.
- A monitor hands over the loop of a request that has run for one to two milliseconds while other connections of the loop have input or other requests of it wait. Until then they wait: a quick request that arrives behind a long one can start one to two milliseconds late, where a thread per connection would let the kernel share the CPU at once. A server whose quick requests must stay quick beside long ones is better off without loops.
- The clients (addresses) that have complete requests are served in turn, one request each. Within a client the connections take turns too, however many requests one has pipelined.
- A loop that has more to do than it gets done gives connections to a loop that sleeps. They stay there. A connection moves only between its requests.

N loops use about N CPUs for requests that compute and end within a millisecond: such requests run on their loop's own thread, one after another. The same holds for requests that wait on a stack of their own: what they do between their waits shares the CPU of their loop, so many of them with thousands of short statements each take longer on one loop than with a thread each. The monitor does not change that. It acts when one request lasts, not when many wait, and a loop has one owner at a time, so another thread would replace the first and not add to it. For these requests use `auto`, one loop per CPU.

The limits and deadlines are those of the default. The loop asks for a request's S-1 slot when a thread of the default mode would: when its head is complete, or with a body when that begins, and not when its turn comes. So a request in a loop's queue holds one of the S-1 slots and counts against S-16, or it waits in S-3 (without a thread) until a slot is free or S-8 has passed, or it is answered 503. S-3 is one queue for all loops and threads, first come, first served except for a client at S-16. While a loop runs a request it does not read, so a request that arrives meanwhile is counted when the loop next looks, which it does between requests at least every quarter of a millisecond, and through the monitor when one request takes longer.

A request that has begun changes its thread only when it has waited on its own stack and its loop has changed hands meanwhile. Requests of one connection stay in order. An idle connection holds no thread, so the threads are bounded by the loops, the requests being served on a thread of their own or waiting for a body, and a few spares. A request that waits without a thread holds its S-1 slot, its VM and the part of its stack it has used. `neura_inproc_executor_connections`, `neura_inproc_executor_threads`, `neura_inproc_executor_handoffs_total` (by `cause`, `wait` or `long`), `neura_inproc_executor_suspensions_total` (waits without a thread) and `neura_inproc_executor_moves_total` are on `/metrics`.

To hold many idle connections, raise `--max-connections` (S-4, 1,024 by default) and the descriptor limit. A connection of a loop that waits for its next request costs about 0.3 KiB of the host's memory and no thread; with a thread per connection it is about 50 KiB. Input buffers belong to the loop, which lends one at the first byte of a request and takes it back once the connection has been idle for 0.1 to 0.2 seconds; a busy connection keeps its own. The loop keeps 16 for the next requests and returns the others to the system after a burst: from about 0.3 seconds after they were last used, 16 every millisecond. A client that has sent part of a head holds one until its head is complete or its 10 seconds have passed. What one connection sent is never visible to the next that has its buffer. When many of them ask at once, S-3 is the next limit: raise `--max-queue` with it, or some of their requests are answered 503.

For network-enabled task images importing TCP connect or system resolution, the host attaches a shared DNS pool after forking. Four workers serve up to 256 admitted jobs. A waiting task yields to its siblings. Version 1 of `neura.net.resolve` retains its non-cancellable task contract. A resolver call can finish after a request ends, using its own copies of the inputs. See [host services](NVM#host-services) for limits and failures.

Each request has its own limit of 16 overlapping HTTP client exchanges, and another of 16 overlapped TLS connects, with `Busy` beyond it, as in a worker process. An exchange or connect holds a socket and, unless it is plain HTTP to a numeric address or `localhost`, a thread; an exchange with a thread also holds an `eventfd`. The host thus holds at most 16 times S-1 exchanges and as many connects (128 of each with the defaults); raise the descriptor limit with S-1 where handlers fetch. A request that ends, traps, is cancelled or passes its deadline with exchanges in flight cancels them and waits for their threads before its S-1 slot is free. The cancellation ends a thread's wait for the network or for a name at once, so a handler that answers with a fetch still in flight, as after `Tasks.first_ok`, frees its slot without delay. What can hold it is a read of the system's CA certificates under way, which each `https` exchange and each TLS connect without a CA file of its own makes (about 10 ms of CPU for 120 certificates) and which cannot be interrupted. A cancelled exchange does not begin that read. Measured on 4 CPUs (Xeon, 2.8 GHz) with runs that end within 15 ms of starting 16 `https` exchanges: one run at a time ended in 20 to 40 ms (median; at most 52), eight at once in 120 to 141 ms (median; at most 457). A worker process that ends with its request (Linux) cancels its exchanges and leaves without waiting for them.

Lookups of these host names, in every isolation mode, share four threads per process. A lookup cannot be interrupted: one that the name server does not answer keeps its thread after its request has ended, until the system's resolver gives up. In-process requests can thus delay each other's lookups, also after one of them has ended, each under its own timeout.

## Requests and failures

The host rejects before any worker runs: a malformed request line or field, a folded field, a missing or repeated `Host`, both `Content-Length` and `Transfer-Encoding` (400); a transfer coding other than `chunked` or an unknown method (501); a head over S-5 (431); a `Content-Length` over S-6 (413). It answers `Expect: 100-continue` before it reads the body. Requests on one connection are served one at a time, in order, with keep-alive.

A request without a body is given to a worker at the end of its head; a request with a body, when its first body byte arrives (a head whose body never starts holds a connection, not a worker). Its body streams to the worker as the client sends it; the worker starts running at once. A chunked body that grows past S-6, or whose chunk syntax is wrong, is found while it streams: the worker is killed and the answer is 413 or 400 if nothing was sent. The response streams back to the client as the worker produces it, once the request body has been received; a handler that answers before reading the body has the rest read and discarded, and the connection is kept. A client that stops reading slows the worker down: each write waits for the client (backpressure), within S-8.

A ready worker whose process has ended is never given a request: the host discards it and uses another, and logs it. The same holds for a worker whose channel refuses the assignment itself; when its replacement refuses too, the answer is 500 and no third worker is tried. Because a worker runs no Neura code before it takes its assignment, this never runs a request twice; a worker that ends after its assignment is not replaced, and its request is answered as below.

| Event | Answer |
| --- | --- |
| S-1 workers busy and S-3 waiting | 503 with `Retry-After: 1`, no worker started |
| The handler returns `Err` | 500 `{"error":"internal"}`, the error logged |
| The program traps, or the worker ends without a response | 500 `{"error":"internal"}`; the trap is on standard error and the failure in the log with the request identifier |
| A complete response body exceeds S-7 | 500 |
| The execution passes `--max-steps` | 500; the step-limit trap is on standard error |
| The body sends no byte for `--body-idle-timeout`, or falls below `--min-body-rate` (S-15) | 408 and the connection closes (HTTP/2: the stream's answer is 408); the worker is killed |
| S-8 passes | The worker is killed, 504 `{"error":"timeout"}`, or, inside a streamed response, the connection is closed. A host call (an SQL statement) that the deadline interrupts ends the request the same way, even when the worker answers or exits first |
| The program traps or a producer fails inside a streamed response | The connection is closed without the last chunk: the client sees a truncated body |
| The host is draining | 503 |

A failed request affects no other request: each runs in its own process.

A longer S-3 lets more requests wait; it does not let the host answer more. When clients give up after a deadline of their own, choose `--max-queue` so that a full queue is served well within it: about the requests per second the host answers, times the seconds a client waits, less the time a request takes. S-3 is first come, first served, and a request stays in it when its client has gone, because a client that has only ended its sending side is still answered. Past that length the host therefore works for clients that have left, and goes on doing so while requests come faster than it answers them.

In the default mode each worker channel serves exactly one request, and the host never reuses a worker. The host gives a worker one Assign in its life and never puts it back among the ready workers; when the exchange ends (at the worker's `Done`, a second response head, a broken frame, the deadline, or a failed client) the host closes the channel and hands the process to the reaper. Whatever a worker sends after that is read by no one, so a second response cannot reach the next request on the connection, which gets a new worker. The channel's frame checks (`ChannelSequence` in `src/server/worker_wire.cpp`) also refuse a second Head, a second Done and any response frame before the Assign, as a broken protocol. A ready worker whose channel is readable before its Assign is discarded. A worker the host starts for a request is not checked that way: whatever it sent before its Assign is read as its answer to that one request, which is the only request it can answer. The worker is the program under the host's limits, so a wrong answer to its own request is a program bug, not a crossing between requests. `server_host_test.py` checks both cases with a worker that sends two whole responses, and with workers that send one before any Assign.

The time limits only bound what one connection holds; a server reachable by untrusted clients should sit behind a reverse proxy that buffers request bodies and limits connections per client. S-16 counts the client address the host sees: behind a proxy every request has the proxy's address, so raise `--max-client-workers` to S-1 there.

| Limit | Bounds | Default |
| --- | --- | --- |
| S-5 head bytes, head timeout | A request head: its size and the time to send it (10 s) | 16,384, 10 s |
| S-15 body idle timeout and rate | Each request body's pace, counted only while the host waits for the client | 10 s, 1,024 bytes a second |
| S-8 request timeout | One request, from its head to its last response byte | 30 s |
| S-1, S-16 | Requests executing at once, all and per client address | 8, 4 |
| S-3 | Requests waiting for a slot | 64 |
| S-4 | Open connections; past the descriptor limit new connections are closed at once | 1,024 |

At start the host raises its soft descriptor limit (`RLIMIT_NOFILE`) toward about three descriptors per S-4 connection and per worker slot, and logs a warning naming the limit when the hard limit is lower. A host that runs out of descriptors accepts each pending connection with a reserved descriptor and closes it at once, waits 100 ms before it accepts again, and logs the failure at most once every 10 seconds, with the count of repeats.

### Worker environment

An API worker (and the zygote) gets an explicit environment. Render workers always get an empty environment. With `--allow-env` it is the host's; without it, only the variables the runtime and its libraries read: `NEURA_*`, `PATH`, `HOME`, `TMPDIR`, `TZ`, `LANG`, `LC_*`, `LD_LIBRARY_PATH`, `DYLD_LIBRARY_PATH`, `SSL_CERT_FILE`, `SSL_CERT_DIR`, the sanitizers' `*SAN_OPTIONS` and `LLVM_PROFILE_FILE`. Either way the variables named by a pool's `sql.<pool>.password_env` setting are left out, and so is every `PG*` variable when a PostgreSQL pool is configured, so a pool password stays in the host. `--config-env-prefix` does not read those variables. On Windows the host's variables are kept without `--allow-env` too, since a process there needs system variables; the secrets are still left out.

### Process confinement

API workers are not sandboxed. An API worker runs as the host's user, sees the host's file system and network, and is held by the capability checks of the runtime, its environment and the limits above. What the host does besides:

| Measure | Where |
| --- | --- |
| The host is not dumpable: another process of the same user, a worker included, cannot attach to it or read its memory, and it writes no core file | Linux (`PR_SET_DUMPABLE` 0); FreeBSD (`PROC_TRACE_CTL`). Not on macOS or Windows |
| Workers and the zygote set `no_new_privs`, so no exec of theirs gains privileges | Linux; FreeBSD 14 (`PROC_NO_NEW_PRIVS_CTL`) |
| With a TLS key or an SQL pool loaded, the host and its workers write no core files (`RLIMIT_CORE` 0) and the workers are not dumpable | POSIX; not dumpable on Linux and FreeBSD |
| A worker inherits only descriptors 0 to 3: the host opens every descriptor close-on-exec from creation (`SOCK_CLOEXEC`, `accept4`, `O_CLOEXEC`), and on Apple `posix_spawn` uses `POSIX_SPAWN_CLOEXEC_DEFAULT` | Linux and the BSDs; Apple (checked by CI only); Windows lists the inherited handles |

An API worker can still read every file and reach every address the host's user can, through a runtime bug, even without the capability to; run the host as a user that owns nothing else. [A design note](https://github.com/libneura/neura/blob/main/docs/design/WorkerSandbox031.md) describes a seccomp or separate-user sandbox.

Each API worker runs the image with the limits of `neura run`: `--max-steps` (default 100,000,000), 10,000 frames, and the default heap. The step limit is one value for every request: neither design note defines a per-route limit, and the host does not know the routes, which the program's router resolves. Each worker always has the console, clock and entropy services and the application services. Files, network and environment are denied unless the host grants them; native code is always denied. A worker's console output goes to the host's standard error.

## HTTP/2

In builds with `NEURA_ENABLE_SERVER_HTTP2` (the pinned nghttp2 1.71.0, linked statically) the host also speaks HTTP/2:

- On a TLS listener, ALPN offers `h2` before `http/1.1`; a client that picks `h2` is served HTTP/2, one that picks `http/1.1` or offers neither, HTTP/1.1. `--no-http2` offers `http/1.1` only.
- On a plain listener, `--h2c` accepts HTTP/2 with prior knowledge: a connection that starts with the HTTP/2 client preface is HTTP/2, any other HTTP/1.1. Use it behind a reverse proxy that speaks h2c to the host. `Upgrade: h2c` is not supported (the request is served as HTTP/1.1), and the host never pushes.
- Each stream is one request, served exactly as an HTTP/1.1 request is: the same admission (S-1, S-3; 503 as an HTTP/2 response), deadline, limits, worker and answers. Streams on one connection run at once, up to S-14 (`--max-streams`); a stream past it is refused with `RST_STREAM(REFUSED_STREAM)`, which a client may retry.
- A stream whose head does not end it has no known body length yet, even when the head declares a `content-length`: reading the whole body waits for the end of the stream, so data past the declared length is a stream error, and an end that never comes is answered as any stalled body is: 408 after the body idle timeout (S-15), or 504 when the request deadline (S-8) comes first. A worker and the host process answer alike.
- S-5 bounds the decoded header list (each field counts its name, its value and 32 bytes), advertised as `SETTINGS_MAX_HEADER_LIST_SIZE`; past it the answer is 431. The HPACK table is 4,096 bytes.
- Flow control is the backpressure: a client that stops reading stops that stream's worker, within S-8, and not the other streams. The host reopens a stream's receive window only as its worker reads the body.
- A client that resets a stream (`RST_STREAM`), or closes the connection, before the stream's response has ended cancels the request: its worker is killed at once and the request is not retried. A connection that closes after a response has ended leaves that worker to finish, as under HTTP/1.1 (writing its `--record-dir` trace, for one).
- A stream's header block must end within the head timeout (`HEADERS` and its `CONTINUATION` frames, at most 8 of them), even while other streams run; past it the connection ends with `GOAWAY(NO_ERROR)`. A connection error, such as another frame inside a header block, sends `GOAWAY` and closes the connection at once.
- Frames that ask for work and serve no request (PING, SETTINGS, PRIORITY, empty DATA without END_STREAM, WINDOW_UPDATE under 1,024 bytes) spend a budget of 500 per connection, refilled at 100 a second; past it the connection ends with `GOAWAY(ENHANCE_YOUR_CALM)`. nghttp2 also ends a connection past 1,000 queued ACKs, 32 entries in one SETTINGS frame, 5,000 queued frames, RST_STREAM beyond 1,000 then 33 a second, or protocol glitches beyond 1,000 then 100 a second.
- A request field whose value has CR, LF, NUL or surrounding whitespace, or whose name is invalid, resets its stream with `RST_STREAM(PROTOCOL_ERROR)`; a value that is not UTF-8 is answered 400, as over HTTP/1.1. A `:path` that is not origin form (`/...`, or `*` for OPTIONS) is answered 400.
- On `SIGTERM` each connection sends `GOAWAY`; the streams already accepted finish within S-12, new ones are refused. An idle connection is closed with `GOAWAY` after the keep-alive time. `SIGHUP` reloads the certificate and keeps offering `h2`. The admin listener speaks HTTP/1.1 only.

A build without the option speaks HTTP/1.1 only: TLS listeners select `http/1.1`, and `--h2c` fails the start.

## Release archives

The Linux and macOS release archives on x86-64 and arm64 link the three server components statically. They use OpenSSL 4.1.0 for TLS, nghttp2 1.71.0 for HTTP/2, and libpq 18.7 for the [PostgreSQL provider](Sql#building). [`packaging/build-server-components.sh`](https://github.com/libneura/neura/blob/main/packaging/build-server-components.sh) builds them from the sources the server component lock pins, after checking each archive and licence text against the lock's SHA-256. The POSIX release workflow and Linux Tier 1 build use these configure options:

```text
sh packaging/build-server-components.sh <prefix>
cmake -S . -B build -DCMAKE_BUILD_TYPE=Release \
  -DNEURA_ENABLE_SERVER_TLS=ON -DOPENSSL_ROOT_DIR=<prefix>/openssl \
  -DNEURA_ENABLE_SERVER_HTTP2=ON -DNEURA_NGHTTP2_ROOT=<prefix>/nghttp2 \
  -DNEURA_ENABLE_POSTGRES=ON -DNEURA_LIBPQ_SOURCE=<prefix>/postgresql -DNEURA_LIBPQ_BUILD=<prefix>/postgresql \
  -DNEURA_COMPONENT_LICENSES=<prefix>/licenses
```

`NEURA_COMPONENT_LICENSES` installs the licence texts (OpenSSL's Apache License 2.0, nghttp2's MIT licence and the PostgreSQL licence) in `share/doc/neura/third-party` with the core component; a `NEURA_PORTABLE_RELEASE` build that links a component refuses to configure without its text. The release workflow fails when the build links an OpenSSL or nghttp2 from anywhere else, and when a tool or `libneura-core` exports a function of the components; it runs the host's tests (`server-host` with TLS and HTTP/2, `server-host-h2c`, `server-sql`) on every target and `server-sql-postgres` on Linux, whose runners have Docker. On macOS the TLS and HTTP/2 tests pass, the cases that need `/proc` or the Linux worker zygote are skipped, and so is the refused-assignment case, whose test hook refuses in a way only Linux reports to the host, and the PostgreSQL provider is built but not tested, for want of Docker; and it serves the example over HTTPS with HTTP/2 and over h2c from each installed archive ([check 15](ReleaseProcess#what-the-release-workflow-checks)).

`neura-server-host` and `libneura-core` each hold a copy of OpenSSL: the host's TLS listeners use its own, and `Std.Net.Tls` and libpq, in `libneura-core`, use the library's. On Linux the native launcher holds a third, for `Std.Net.Tls` in executables that `neura build --native` makes, which accounts for most of the 6.8 MB by which a native Hello World on x86-64 outgrows 0.2.1-rc.3's (11,953,251 bytes against 5,127,992; the static OpenSSL libraries hold 6.5 MB of code and data). The copies are why the SDK archive outgrows the [size budget](https://github.com/libneura/neura/blob/main/docs/design/Release030.md) of 0.3.0. The OpenSSL of the archives reads `/etc/ssl/openssl.cnf` and takes its default trust anchors from `/etc/ssl` ([installation](Install#supported-platforms)).

The Windows archives carry HTTP/1.1, HTTPS, HTTP/2 and SQLite, and no PostgreSQL provider. On Windows the release workflow runs the server check (check 15) with `--server-components`: it requires HTTPS with HTTP/2, h2c, and a `postgresql://` pool refused as the Windows limit. See [release qualification](ReleaseProcess#what-the-release-workflow-checks).

## Endpoint sessions

An `.Auth("staff")` endpoint runs only after the host has resolved a principal for the
`staff` policy. The dispatcher checks this before it decodes arguments or calls the validator.
An endpoint can inherit a module's policy, set its own, or use `.Public` for an empty principal.
Passing a user id in a request never changes `context.principal`.

The application chooses its identity provider and decides which accounts have the named policy.
Supply a verifier of type `func(app.Request) -> Result<string>`. Return a stable user id after
authentication and authorization, an empty string for a rejected login, or an error if the
verifier failed. Keep the verifier and its keys on the server. Use an established identity
service or password verifier. Do not accept a policy or user id on the client's word.

<!-- example: fragment: application supplies verify_staff and the imports of Std.App and Std.Core.Result -->
```neura
.[Server("/api"), Auth("staff")]
export const Accounts = module (
    .[Endpoint("POST /login"), Public]
    export const login = func(context: app.RequestContext) -> Result<bool> =>
        context.login_with("staff", verify_staff);

    .Endpoint("GET /who")
    export const who = func(context: app.RequestContext) -> Result<string> =>
        Result<string>.Ok(context.principal);

    .Endpoint("POST /renew")
    export const renew = func(context: app.RequestContext) -> Result<bool> {
        last _ = context.renew()?;
        return Result<bool>.Ok(true);
    };

    .Endpoint("POST /logout")
    export const logout = func(context: app.RequestContext) -> Result<bool> {
        last _ = context.logout()?;
        return Result<bool>.Ok(true);
    };
);
```

`login_with` checks the request origin and marks the exchange private before invoking the
verifier, including on a rejected login. If the application has already verified the user,
`context.login(policy, identity)` stages a login directly. Policy names use 1–1,024 ASCII
letters, digits, underscores, dots or hyphens. Identities use 1–1,024 UTF-8 bytes without
ASCII control characters. Both APIs need the server's `http_server` and `app` capabilities.
The [session test](https://github.com/libneura/neura/blob/main/tests/server/fixtures/sessions.nra) uses fixed test assertions.

Enable managed sessions with `sessions.origin` in the host configuration. The store uses
the host's SQLite build and needs no SQL grant or pool in the application.

| Key | Meaning | Default |
| --- | --- | --- |
| `sessions.origin` | Exact browser origin including any non-default port, such as `https://app.example`, without a trailing slash | Managed sessions off |
| `sessions.directory` | Private directory for `sessions.sqlite3`, relative to the last configuration file or the working directory | In memory, lost on host exit |
| `sessions.ttl` | Seconds after login or explicit renewal, 1–31,536,000 | 1,800 |
| `sessions.lifetime` | Maximum seconds after login, 1–31,536,000, including renewals | 28,800 |
| `sessions.capacity` | Maximum active records, 1–1,000,000: the operator's hard limit | 10,000 |
| `sessions.per_principal` | Maximum active records of one policy and principal, 1–1,000,000. A login past it first removes that principal's oldest records (earliest expiry) | 16 |
| `sessions.per_peer` | Maximum active records across all accounts for one direct IPv4 address or IPv6 /64, 1–1,000,000 | One quarter of capacity rounded up, at most 256 |

Use a dedicated, trusted parent directory outside the web root and any worker file grants.
The host creates the last directory privately or checks its ownership and permissions.
Treat the database and backups as private user data. They contain policy, principal, expiry,
absolute deadline and an origin-bound SHA-256 digest of the token. Use one store per application.
Login and renewal generate a fresh 256-bit token from the operating system. A browser has one
managed policy and principal at a time. Logging in again replaces the presented session. One
principal holds at most `sessions.per_principal` sessions, so an account whose client never sends its
cookie back displaces only its own oldest sessions. The last tenth of capacity (rounded down)
is reserved for principals without a session: a repeat login at that point replaces one of the
principal's own oldest sessions instead of increasing occupancy.
Renewal requires a live managed session validated on this request. Logout revokes the
presented session and clears the cookie. Reads never extend the deadline.

The host commits at most one change when it accepts a 2xx response head. An earlier handler
failure leaves the old session intact. Two concurrent renewals can consume a token only once.
The loser receives 401. Expired rows are reclaimed before creating a session. A full or
unavailable store at commit yields 503. A lost reply after commit can require a fresh login.
The host records an origin-bound digest of the login's network address bucket, not forwarded
headers. Renewal retains the bucket even when the client roams. Pre-upgrade sessions remain
valid and count towards global and principal limits but have no peer bucket. A full peer
bucket returns 503 without displacing other accounts. Clients behind the same NAT or reverse
proxy share a budget; set `sessions.per_peer` for the expected audience and enforce client
limits at the proxy. Distributed signups can still exhaust finite capacity. Limit account
creation and login rates before calling `login` or `login_with`.
Session changes are independent of application SQL transactions. Authenticated replies and
session changes use `Cache-Control: private, no-store`, overriding `.Cache`.

HTTPS uses the host-only `__Host-neura_session` cookie with `Secure`, `HttpOnly`,
`SameSite=Strict`, `Path=/` and a bounded `Max-Age`. Only local development may use
an HTTP origin on `127.0.0.1`, `[::1]` or `localhost`, with a loopback peer and a
separate `neura_session_dev` cookie without `Secure`. The host removes these cookies
before assigning a worker. Serve the site directly on the configured origin. Forwarded
headers cannot override the scheme or host. Session actions require POST, PUT, PATCH or
DELETE with exactly one matching `Origin` and one `Neura-Version` header. A managed
request carrying `Sec-Fetch-Site` must say `same-origin`. A mismatching origin yields
403. See the [OWASP session guidance](https://cheatsheetseries.owasp.org/cheatsheets/Session_Management_Cheat_Sheet.html),
[CSRF guidance](https://cheatsheetseries.owasp.org/cheatsheets/Cross-Site_Request_Forgery_Prevention_Cheat_Sheet.html)
and [cookie prefix rules](https://developer.mozilla.org/en-US/docs/Web/HTTP/Reference/Headers/Set-Cookie).

Existing deployments can still configure `auth.staff.token` for a bearer credential or
the legacy `neura_session` cookie. Its principal is `auth.staff.principal` or the policy name.
Omit that setting when using managed sessions exclusively. These static credentials last
until the configuration changes. A token must be at least 16 bytes long: the host refuses to start
with a shorter `auth.<policy>.token`, which nothing would stop a client from guessing. Use a random
value, such as 32 random bytes in hexadecimal. Login, renewal and logout operate only on managed cookies.
Duplicate or conflicting credentials fail authorization. The host compares a presented value with
each configured token through fixed-size SHA-256 digests, in time that does not depend on either
length. An `Authorization: Bearer` header or a `neura_session` cookie whose value is a configured
token is removed before the request reaches a worker, so application code never reads it. The
legacy cookie is an ambient credential, which a browser also sends on cross-site requests: a
POST, PUT, PATCH or DELETE it authorizes needs one `Origin` equal to `sessions.origin` (or one of
`origin`, or the request's scheme and `Host` when neither is set), one `Neura-Version` header, and
`Sec-Fetch-Site: same-origin` when that header is present; otherwise the answer is 403. A Bearer
header is not ambient and needs no origin. Provision secrets outside source
control, the command line and any worker-accessible directory.

### Origins and host names

| Key | Meaning | Default |
| --- | --- | --- |
| `origin` | The deployment's own origins, comma-separated, each `http://` or `https://` with a host and optional port, without a path | `sessions.origin` when that is set, otherwise none |

With `origin` set, the host answers only requests whose single `Host` header names one of these origins'
host and port (compared without case); any other gets 421 before a worker runs. A generated endpoint's
check that a call comes from the application's own page compares the `Origin` header with these origins.
Without it, that check compares `Origin` with the request's scheme and `Host`, which any name that resolves to
the host satisfies: a page on an attacker's name that resolves to a loopback or intranet address (DNS
rebinding) could then call `.Public` endpoints as the same origin. Deployments set `origin`. `neura dev`
passes `--local-hosts`, which answers only `127.0.0.1`, `localhost` and `[::1]` with a listener's port.
When both are set, `sessions.origin` must be one of `origin`. The host checks `origin` and every
`sessions.*` setting before it opens an SQL pool or applies a migration, so a typo fails the start and
changes nothing.

## Configuration, logs and signals

`Context.config(key)` reads the environment variable `<prefix><key>` when `--config-env-prefix` is set, then the `--config` values, then the configuration file. The worker asks the host for each value over its channel. It never receives the whole configuration. Keys beginning with `sql.`, `auth.` or `sessions.` remain in the host and return `None`. The host also removes prefixed authentication and session settings from the worker environment, even with `--allow-env`.

The host and its workers write JSON lines on standard error: `time_ms`, `level`, `request_id` when there is one, `message`, and named fields. A worker replaces each copy of a request credential in a record's message, field names and field values with `[redacted]` and keeps the rest of the record. The credentials are the values of at least 8 bytes of the `Authorization` and `Proxy-Authorization` headers (the part after the scheme), the `X-API-Key`, `X-Auth-Token` and `X-CSRF-Token` headers, the host's session cookies (`__Host-neura_session`, `neura_session_dev` and the legacy `neura_session`), and the cookies named in `log.credential_cookies`. Any other cookie is client data, not a credential, so a client cannot blank chosen text in its own records (`Cookie: x=/admin/delete`). List an application's own session or API cookies there, separated by commas (`log.credential_cookies=sid, api_key`); a name that is not a cookie name stops the host at startup. A worker remembers at most 64 credentials and 64 KiB of them; past that, later values are not remembered, and the authorization headers and the host's session cookies are taken first, so a flood of other values cannot push them out. A message and each field are cut to the 16 KiB record limit before the search, which is linear in their length, and a credential that the cut ends in the middle of is replaced too. During a login, renewal or logout the application started, its records are written as `[redacted]` whole. No request header switches the log off. A program's `neura.app.log` call whose fields include one of the names `time_ms`, `level`, `request_id`, `message` or `truncated` fails with `InvalidInput` (4) and writes nothing, so a field cannot stand in for the record's own keys. A record longer than 16 KiB keeps its first 2 KiB of message and gains `"truncated":"true"`.

`SIGTERM` and `SIGINT` stop accepting, answer 503 with `Retry-After: 1` to requests still waiting for admission, refuse new requests, wait up to S-12 for admitted requests and for the worker of each answered request to exit (with `--record-dir`, after its trace is written; a worker past its grace period is still killed), kill the remaining workers and exit (status 0, or 1 when a request was still running). `SIGHUP` rereads the certificate and key; a failed reload keeps the previous pair. When the host itself is killed, its workers see their channel close and exit.

On Windows, Ctrl+C and Ctrl+Break start the same drain. The worker process bound is S-1 + S-2 + 1 because Windows uses exec workers and has no zygote.

## The admin listener

With `--admin-listen 127.0.0.1:9090` the host answers, outside worker admission and before the startup check ends:

| Request | Answer |
| --- | --- |
| `GET /livez` | 200 `ok` while the host process runs |
| `GET /readyz` | 200 `ready` after the startup check passed and the listeners are bound; 503 `starting` before, 503 `draining` during the drain, 503 `stopping` while a failed start ends |
| `GET /metrics` | The Prometheus text format (version 0.0.4): `neura_http_responses_total` by status class, `neura_http_rejected_total`, `neura_http_timeouts_total`, `neura_worker_starts_total`, `neura_worker_abnormal_exits_total`, `neura_worker_retries_total`, the gauges `neura_http_in_flight`, `neura_workers_running` (slots in use, each held until its worker is reaped), `neura_workers_ready`, `neura_requests_waiting`, `neura_ready`, and every counter and gauge the program set with `Context.count` and `Context.gauge` |

Another method is 405, another path 404. An application metric name is `[A-Za-z_:][A-Za-z0-9_:]*` of at most 128 bytes, keeps the kind it was first used with, and the host keeps at most 1,024 of them; a name past that answers `TooLarge`. The listener has no authentication: bind it to loopback or a private network. On a connection from a loopback address, the admin listener answers only a request whose one `Host` is `127.0.0.1`, `localhost` or `[::1]` with an admin listener's port, as `--local-hosts` requires of the main listeners; another is 421, so a page on another name that resolves to the loopback address (DNS rebinding) cannot read `/metrics`. A connection from another address, such as a health check by IP against an admin listener on a private network, is not restricted.

## Record and replay

With `--record-dir`, each worker records its execution's host requests and completions. It masks
incoming authorization, proxy authorization, cookies, Set-Cookie, X-API-Key, X-Auth-Token and
X-CSRF-Token headers. A reply that sets a cookie, an outgoing HTTP call with a credential
header, or a copy of a known credential elsewhere in the trace suppresses recording; here every
cookie value of at least 8 bytes counts as a credential, not only those the log replaces, and a
request with more credentials than the log's bound (64 values, 64 KiB) is not recorded. A generated
`.Auth` call replays the principal lookup offline. A custom handler that inspects a masked value
may diverge. Login, renewal and logout calls suppress the whole recording and redact subsequent
application log messages. A request marked `Neura-Sensitive: 1` also suppresses recording; it does not change
the log. `neura run --record` prints a one-line note naming the reason when it writes no trace.
Keep traces private. They can contain principals, request and response bodies, SQL and
other application data. Never log secrets or send them in URLs. Disable recording while
handling sensitive data outside these APIs. See also [browser traces](Providers#browser-traces).
The recorded image runs without a host, a socket or a client.

```text
neura run --replay traces/<request id>.trace hello.nvr
```

Under `neura run` without a trace, a server image binds its application services but every call fails with `CapabilityDenied`, and `Std.App.run` returns `Failure` with the message `run this image with neura-server-host or neura serve`.

## Not in 0.3.1

HTTP/3, WebSocket and other upgrades, `Upgrade: h2c` and server push (approved decision 9 of the design note, as amended for HTTP/2), and trusted proxies. See the [implementation status](https://github.com/libneura/neura/blob/main/docs/design/Backend030.md#implementation-status-2026-11-17).

## Experimental prepared App on Linux

The native host has a separate opt-in preview for a **trusted, reviewed,
SHA-256-pinned App image**. It is not the default `neura serve` path and
does not qualify the parallel scheduler or a production service.

```sh
neura-server-host --experimental-prepared-app <reviewed-sha256> \
  --listen 127.0.0.1:8080 /path/to/app.nvr
```

The switch must be the first argument. Use exactly one explicit IPv4
loopback endpoint; port `0` selects an ephemeral port. The only other
accepted switches are `--max-in-flight` (1–3; default 3),
`--max-connections` (1–128; default 32), `--request-timeout`
(1–5 seconds; default 2), and `--drain-timeout` (0–5 seconds; default 3).
Options from the normal host are not silently ignored: TLS, HTTP/2,
authentication/session configuration, web assets and rendering, SQL,
ambient/provider capabilities, replay and native execution are not
supported by this profile.

The host validates its configuration and starts a dedicated process from
its own executable through Linux procfs before binding. The process verifies
a sealed copy of the pinned image, runs a bounded App startup check, and
installs App-phase kernel syscall restrictions before the check executes.
The pin does not authenticate a publisher or make the image safe to run
as untrusted code. Later worker incarnations reuse the same sealed image.
Each request has a separate App execution and heap; the worker is replaced
after a bounded number of assignments or an expired deadline-anchor bank.

Only bodyless GET and small buffered responses (up to 512 body bytes)
are supported. The Host authority must name the listener's actual port
at `127.0.0.1` or `localhost`. Credential and unsupported headers are
rejected before App evaluation. The bounded mailbox is both host and
client admission accounting: some slots may wait for an authenticated
worker, and no separate v1 queue is used. The host replies 503 when full
and never retries a committed assignment. A disconnected or timed-out
request keeps its slot until the worker acknowledges cleanup or has been
reaped. Physical worker loss may also fail other work assigned to that
process. The connection responder owns all HTTP writes. On drain, the
host closes admission, supervises cleanup, then shuts down remaining TCP
connections.

This profile requires the supported Linux/glibc process, descriptor and
seccomp facilities. Startup fails closed if those facilities or the
image's exact provider profile are unavailable. The preview never falls
back to v1. Do not expose this local diagnostic profile through a proxy
or use it in place of a production host.
