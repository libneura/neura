<!-- Generated from docs/ContinuousIntegration.md by scripts/generate-wiki.py. Edit that file, not this one. -->
# Continuous integration

[Wiki home](https://github.com/libneura/neura/wiki) · [Language overview](https://github.com/libneura/neura/wiki/Overview) · [Feature status and open decisions](https://github.com/libneura/neura/wiki/Status)

GitHub Actions checks every pull request before it is merged and publishes the [website](https://github.com/libneura/neura/blob/main/docs/Site.md) from `main`. The workflows are in [`.github/workflows/`](https://github.com/libneura/neura/tree/main/.github/workflows), and the scripts they run are in [`scripts/`](https://github.com/libneura/neura/tree/main/scripts), so each check can be run from a checkout.

## Tier 1: pull request checks

[`tier1.yml`](https://github.com/libneura/neura/blob/main/.github/workflows/tier1.yml) runs on every pull request, on every push to `main`, and on merge queue entries.

| Job | What it runs | Fails when |
| --- | --- | --- |
| Documentation and workflows | `scripts/test-checks.py`, `scripts/check-workflows.py`, `scripts/check-docs.py`, `scripts/update-stdlib-wiki-api.py --check`, `scripts/generate-wiki.py --check`, `scripts/gen-kernels.py --check`, and `scripts/build-site.py --check` | A check script misbehaves on its own test inputs; a workflow breaks a [workflow rule](#workflow-rules); a link in a tracked Markdown file names a missing file, wiki page, or heading; a standard library reference page is stale; a generated wiki page differs from the docs page it is generated from, or `wiki/` holds a page that is neither generated nor listed as hand-written; or the kernel table, the kernel reference, or the `Std.Internal.Kernels` declarations differ from what `src/kernels/` generates. |
| Build and test (Linux x86-64) | A Release build with GCC 14 on Ubuntu 24.04 with the server components of the release archives (TLS, HTTP/2 and the PostgreSQL provider, built by `packaging/build-server-components.sh` and cached under a key of the component lock and that script; [server host](Server-Host#release-archives)), `scripts/check-kernels.sh`, `scripts/check-core-closure.py`, then every CTest entry | The build fails; the compiler reports a warning in a file outside `third_party/`; the kernel archive calls a libm function or a libc function other than the memory builtins; a binary of the execution core holds an object of a compiler library or loads `libneura-sdk`, or `libneura-sdk` holds a copy of a core object ([tools](Tooling#tools-and-the-neura-dispatcher)); a test fails, including `doc-examples` when a documentation example does not compile or run as its directive says; a test is skipped, disabled, or not run; or the registered tests differ from the configuration's [inventory](#test-inventories). |
| Runtime-only build (Linux x86-64) | A Release build with `-DNEURA_SDK=OFF` and no submodule, `scripts/check-core-closure.py`, an install of the `core` component, `neura --version`, `neura doctor`, and `neura build`, which must fail and name the missing SDK | The core does not build or install without the SDK; the build reports a warning; `doctor` fails; or `neura build` does not report the missing SDK. |
| Build and test (Windows x86-64, shards 1 to 4) | Four jobs, each a `windows-msvc` build on `windows-2022` with the kernel and core closure checks and the Windows binary layout check, that run the suite between them with `NEURA_TEST_TIMEOUT_SCALE=12` ([Windows shards](#test-inventories)); shard 1 also runs the repository checks. It fetches the Electron 45.3.3 `win32-x64` archive that `hosts/desktop/engine.lock` names, checks its SHA-256 and registers the four desktop tests with it; when it cannot (no Node 22, no Pillow 12.1.1, a failed download or hash), every other test still runs and the job's last step fails with the reason. The Electron cases need an unlocked interactive desktop: without one they report as skipped ([desktop tests](Apps-Desktop)). | Neura's sources emit an MSVC warning, a binary violates the Windows layout, a test of the shard is skipped, fails, or is missing, or the registered tests differ from the inventory. |
| Browser runtime (wasm32) | The browser runtime (`nvm.wasm`, `nvm.mjs`) of the `wasm-runtime` preset, on Ubuntu 24.04 with the Emscripten SDK that `packaging/components.lock.toml` pins (cached by its revision; configure checks it with `scripts/check-emsdk.py`), uploaded for the Linux deployment check and Windows shards ([browsers on Windows](#browsers-on-windows)) | The SDK does not match the lock, or the runtime does not build. |
| Runtime-only build (Windows x86-64) | `windows-msvc` with `NEURA_SDK=OFF`, `core` installation and execution of an `.nvr` built by the SDK job | The core needs the SDK to build or run, a dependency or warning check fails, or `neura build` does not report the missing SDK. |
| Sanitizer core (Linux x86-64) | The memory-safety case's CTest entries, built as Tier 2's address- and undefined-behavior-sanitizer shards (GCC 14, RelWithDebInfo, no static launcher or dispatcher, time limits times 6, a 1 GiB stack): `backend-host`, `backend-tier3-check`, `concurrency-schedules`, `concurrency-tiers-schedules`, `concurrency-monitors`, `concurrency-tiers-monitors`, `pointer-qualification`, `pointer-unused-import`, `backend-vm`, `backend-heap`, `backend-format`, `service-isolation` and `backend-concurrency`. By Tier 2 run 46216579390, it takes at most 20 minutes to build and about 15 minutes (895 s) of tests if they ran one at a time: about 35 minutes in all, within the job's 60. `backend-tier3` (5,373 s there) and `program-fuzz` (3,878 s) stay in the shards ([memory-safety case](https://github.com/libneura/neura/blob/main/docs/design/MemorySafety031.md), gap 7) | A sanitizer reports an error, a test fails, or one of the thirteen is missing or skipped. |
| Tier 1 | Reads the results of the other five jobs | Any job ended as anything other than `success`, including `skipped` and `cancelled`. |

**Tier 1** is the status check that a branch rule should require. The aggregator always runs and fails unless the documentation and workflow job, both Linux jobs, the browser runtime job and both Windows jobs succeeded. The sanitizer core job is outside it until its first green run; a branch rule then requires it, or the aggregator takes it in, as the Windows jobs joined it. The Windows jobs joined it after their first green run (run 44973177211).

The CTest entry `doc-examples` runs [`scripts/check-doc-examples.py`](https://github.com/libneura/neura/blob/main/scripts/check-doc-examples.py), which compiles or runs every fenced `neura` block in `README.md`, `docs/`, and `prompts/`. Each block must have a directive on the line above it (one blank line is allowed): `<!-- example: check -->` for a complete source file that `neura check` accepts; `<!-- example: run -->` for a program whose exact output under `neura build` and `neura run --deny-all` is the `text` block after it; `<!-- example: test -->` for a test module that `neura test` passes; `<!-- example: rejected: <text> -->` for a file that `neura check` rejects with a diagnostic containing `<text>`; and `<!-- example: fragment: <reason> -->` for a block that is not a complete file, which is not compiled and must say why. The check fails, naming `file:line`, for a block with a missing or unknown directive, a fragment with no reason, or a `run` with no `text` block after it. Each block runs in a fresh temporary directory as `example.nra` with `NEURA_GPU=off` and a 60-second limit.

The build and test job sets `NEURA_LIBCLANG_REQUIRED=1`, so a test that needs libclang fails when the library is missing instead of reporting itself as skipped. It also sets `NEURA_USERNS_REQUIRED=1`: `native-install` runs a static executable in an empty root file system, which needs an unprivileged user namespace, and with the variable set the test fails where the host forbids one instead of leaving those checks out with a warning. Ubuntu 24.04 forbids them through AppArmor, so the job first runs `sudo sysctl -w kernel.apparmor_restrict_unprivileged_userns=0` on its runner. The job uploads the build log, the CTest JUnit report, and `LastTest.log` as the `tier1-test-report` artifact, including when a step fails.

Tests of optional platform features do not skip when the runner lacks the feature. `stdlib-net-socket-raw`, `stdlib-net-socket-mptcp`, `stdlib-net-socket-udp-coalescing`, `stdlib-net-socket-seqpacket`, `stdlib-net-socket-ebpf` and `stdlib-net-tls-ktls` probe the host first. Where the feature is available they run the strict test. Otherwise they check the documented refusal: `PermissionDenied` for a raw socket without the OS privilege and `CapabilityDenied` without `--allow-raw`, and `Unsupported` for Multipath TCP, UDP receive coalescing, Unix-domain sequenced-packet sockets (Linux only, so the strict path runs only in the Linux jobs), eBPF off Linux and kernel TLS offload, `PermissionDenied` for eBPF on Linux without `CAP_BPF` (its strict path runs only in the Tier 2 job that runs it as root), `CapabilityDenied` for eBPF without the network group, with the UDP socket or TLS stream still usable. Each prints one line naming the path it ran and why. A probe failure with no documented refusal fails the test. Where `io_uring_setup` fails, `nvm-wait-source-io-uring` runs the same waits through the documented fallback to `poll(2)`.

A pull request that adds, renames or removes CTest entries updates the [inventories](#test-inventories) of the configurations that register them, which makes the change visible in review.

Standalone SDK test builds in Tier 1 and Tier 2 enable `NEURA_TEST_FRAME_HOOKS`, and the native Tier 3 frame recovery test in optimized Linux x86-64 builds exercises `NEURA_TIER3_TEST_FRAME_SEED`, `NEURA_TIER3_TEST_FULL_FRAMES` and the frame liveness audit. The release job keeps the option off, so its CTest suite omits the hook test and the binaries it tests and packages have no frame test hooks.

### Windows TLS, crypto coverage and the eBPF job

**Build and test (Windows x86-64, TLS and HTTP/2)** is a Tier 1 job of its own, which the Tier 1 result requires. It builds OpenSSL 4.1 and nghttp2 with [`packaging/build-server-components.ps1`](https://github.com/libneura/neura/blob/main/packaging/build-server-components.ps1) from the sources that `packaging/server-components.lock.toml` pins: a fetch step downloads and verifies them, and the build step never downloads. The script runs every external program (gpg, tar, Perl, nmake, CMake) through one function that closes its standard input, gives it a time limit (1 to 45 minutes by step), prints a progress line with the last line of its output each minute, and on a timeout kills it with its children and fails naming the step with the end of its output; the build step itself has a 75-minute limit, well under the job's 240. OpenSSL is assembled by the NASM that the lock also pins (its official win64 archive, checked by SHA-256; no NASM of the runner is used), and the script fails when the built `libcrypto.lib` lacks the AES-NI and CLMUL routines. The job caches the result by the lock, the script and the compiler, requires the `openssl-assembler` line of the locked NASM in the components' `components.txt`, and configures the `windows-msvc-tls` preset. It requires CMake to have found the pinned libraries, and runs the TLS and HTTP/2 entries, the QUIC provider and loopback tests (`host-quic-provider`, `stdlib-net-quic-loopback`), the DoQ loopback test `stdlib-net-dns-doq-loopback` and the Windows secret-memory host test. The DoQ test passes its CA bundle explicitly; its one case that verifies with the system trust that `SSL_CERT_FILE` sets runs on POSIX systems only, since on Windows the provider's system trust is the certificate store. Since a passing test prints nothing in the job's log, a step requires the lines that the Windows-only cases print at their end in `LastTest.log`: the junction and forbidden-path counts of `tls-material` and the working-set quota refusal of `host-windows-secret-memory`. The server host test's and the HTTP/2 interop test's curl cases need a curl with HTTP/2: a step lists every `curl.exe` the runner has with its version and passes the first with HTTP/2 to the preset (on the current image that is MSYS2's; Windows' own curl and Git's are Schannel builds without HTTP/2). The job fails when none has HTTP/2, naming each curl it tried with its `Features` line, and when CMake did not take the chosen curl, as Tier 1's Linux job does: an image change that drops the curl is seen, not skipped. **DTLS exception:** `s_server` and `s_client` of OpenSSL's command-line tool read a piped standard input before they look at the socket on Windows (`apps/s_server.c` and `apps/s_client.c`, `has_stdin_waiting` and `raw_read_stdin`), so `stdlib-net-dtls-loopback` cannot type to them there and the printed ping of its `openssl-server` case and the typed commands of its `openssl-client` case never arrive. On Windows the test runs what does work in place of those two cases, with the tool's standard input at end of file from the start: `openssl-server` completes the mutual DTLS 1.3 handshake between the Neura client and `s_server -quiet` and requires `s_server` to send datagrams after the client's first ping (the ping itself is not required to be printed, and `s_server` stops after the handshake, as it does on Linux), and `openssl-client` requires the Neura server to complete the handshake with `s_client`; each prints a `PASS` line. The three key-update cases (`key-update`, `key-update-drop`, `key-update-reorder`) run on every platform: their client is `neura_dtls_key_update_peer` ([`tests/host-standalone/dtls-key-update-peer.cpp`](https://github.com/libneura/neura/blob/main/tests/host-standalone/dtls-key-update-peer.cpp)), a DTLS 1.3 client over the pinned OpenSSL library that requests the update itself and prints each handshake and ACK record. The full cases run on Linux and macOS, and on Windows the test also runs the Neura-to-Neura cases through the relay (handshake, mutual authentication, loss, reordering, duplicates, truncation, timeouts), which exercise the Windows UDP path. A step reports the reduced checks as a warning and a summary line and never fails the job. Tier 1's Linux job requires a curl with HTTP/2 and fails without one. Once the Winsock TLS code passes it, the job is folded into the Windows shards and removed. `release.yml` builds the same components for its Windows build job and its `crypto-windows` jobs, because `windows-release` now links TLS and HTTP/2. PostgreSQL stays a Windows limit of 0.3.1.

Every Windows crypto entry runs in a Tier 1 job, with no skip allowed (`ran` refuses one):

| Coverage | Entries | Where on Windows |
| --- | --- | --- |
| Core and memory | `stdlib-crypto-core`, `-core-lock`, `-core-generic-lock`, `-contracts`, `-random` | shards 1 and 2 |
| Hashes, MACs, KDFs, symmetric | `stdlib-crypto-hash`, `-mac`, `-kdf`, `-symmetric`, `-hybrid` | shards 1 and 2 |
| Asymmetric | `stdlib-crypto-asymmetric` and its `-rsa`, `-ecdsa`, `-hpke-p`, `-hpke-x` parts | shards 3 and 4 |
| PQC | `stdlib-crypto-pqc` and its `-slh-dsa-sign-*` parts | shards 3 and 4 |
| PKI, tokens, enclave | `stdlib-crypto-pki`, `-token`, `-enclave` | shards 1 and 2 |
| Advanced | `stdlib-crypto-advanced` and its `-oprf-suites`, `-bulletproofs-wide`, `-bulletproofs-aggregate` parts | shards 3 and 4 |
| Winsock TLS | `stdlib-net-tls`, `-tls-loopback`, `-dtls-loopback`, `tls-material`, `server-http-tls` | the TLS and HTTP/2 job |

The checkout keeps LF line endings (`core.autocrlf false`), so PEM and JWK fixtures are read as the repository holds them. Tier 2's Windows jobs and the release's `crypto-windows` jobs run the asymmetric, PQC and advanced rows in shards of their own as well.

**eBPF with CAP_BPF (Linux x86-64)** is a Tier 2 job that runs the eBPF provider's strict path as root, which needs `CAP_BPF` and cgroup v2. Every other job takes the refusal path.

**New entries and the inventories.** A change that adds CTest entries adds their names to the inventory of each configuration that registers them, in the same change. The `registered` check fails until it does.

### Browsers on Windows

The Windows shards download the browser runtime job's `nvm.wasm` and `nvm.mjs` into `build/wasm-runtime` before Configure, so CMake registers three web checks: `app-web-browser` (the walkthrough and the test applications through `Std.Web.mount`), `app-web-backend` (a front end calling a Neura server through a proxy) and `project-web-browser` (the reference project's page from `neura build --target web` and from `neura dev` of the installed SDK). Configure passes the runner's `msedge.exe` and `chrome.exe` as `NEURA_TEST_BROWSERS`, which registers a fourth, `app-ui-dom-browser` (the DOM adapter `hosts/web/dom.mjs` on the operation corpus, the shared attribute cases and its own tests), and makes each check fail, rather than leave a browser out, when one is not found. A step records both browsers' versions in the log and in `build/browsers.txt` in the shard's evidence. Chrome and Edge on Windows print nothing for `--version`, so the checks read the executable's version resource instead, and they end a browser with `taskkill /T` because Windows has no process groups to signal. The Linux x86-64 build and test job passes the runner image's `/usr/bin/google-chrome` and `/usr/bin/firefox` as `NEURA_TEST_BROWSERS`, after a step that fails when either is missing and logs both versions, so it registers and runs `app-ui-dom-browser` in Chrome and Firefox. It builds no browser runtime, so the other three are not registered there, and no macOS job names browsers.

### Standalone deployment

Tier 1 runs [the deployment test](https://github.com/libneura/neura/blob/main/tests/project/standalone.py) after building the SDK on Windows
(shard 1) and after the Linux CTest suite. It builds and packages the checked parts example with server
rendering and history routing. It removes the temporary project, clears the launcher's search path and
runs from a directory with spaces and Unicode in its name. The test exercises startup failures, migrations,
static files, interrupted requests, authentication, worker replacement and shutdown. Real browsers hydrate
the page, navigate and fetch updated data using the release WebAssembly runtime. Node and Python run the
probes outside the application.

The Linux job also mounts only the program and its operator configuration in a clean Debian image. The
process runs as an unprivileged user without Linux capabilities, with a read-only root and an executable
temporary filesystem. To reproduce with the [browser runtime](https://github.com/libneura/neura/blob/main/hosts/web/README.md) already built, run
the following from the repository root.

```sh
cmake -S . -B build -DCMAKE_BUILD_TYPE=Release -DNEURA_PORTABLE_RELEASE=ON
cmake --build build --target neura --parallel
python3 tests/project/standalone.py --neura build/neura --wasm build/wasm-runtime \
  --browser /usr/bin/google-chrome --browser /usr/bin/firefox --docker debian:trixie
```

On macOS omit `--docker` and supply the browser executable paths inside the application bundles. On
Windows use a Visual Studio developer shell configured for [the Windows build](https://github.com/libneura/neura/blob/main/README.md) and run

```powershell
cmake --preset windows-msvc
cmake --build --preset windows-msvc --parallel 4
python -X utf8 tests/project/standalone.py --neura build-windows-msvc/neura.exe --wasm build/wasm-runtime --browser "${env:ProgramFiles(x86)}\Microsoft\Edge\Application\msedge.exe" --browser "$env:ProgramFiles\Google\Chrome\Application\chrome.exe"
```

### What Tier 1 does not cover

Tier 1 builds Linux x86-64 with GCC 14 and Windows x86-64 with MSVC. [Tier 2](#tier-2-platform-and-sanitizer-runs) covers macOS, Linux arm64, clang-cl on Windows, and sanitizers when a maintainer starts it. [Tier 3](#tier-3-release-qualification) builds and qualifies release archives.

## Tier 2: platform and sanitizer runs

[`tier2.yml`](https://github.com/libneura/neura/blob/main/.github/workflows/tier2.yml) has no automatic trigger. A maintainer starts it for a branch or commit with `gh workflow run tier2.yml --ref <branch>`. It has a read-only token and no secrets.

| Job | Configuration |
| --- | --- |
| Build and test (Linux arm64) | Release, GCC 14, Ubuntu 24.04 on arm64, `NEURA_TEST_TIMEOUT_SCALE=12`, a 360-minute limit, every CTest entry. |
| Build and test (macOS arm64) and (macOS x86-64, shards 1 and 2) | Release, Apple Clang, macOS 15, libffi and pkgconf from Homebrew, the server components of the release archives (TLS, HTTP/2 and the PostgreSQL provider, built by `packaging/build-server-components.sh` and cached as in Tier 1's Linux job), `NEURA_TEST_TIMEOUT_SCALE=12`, a 360-minute limit, every CTest entry CMake registers on macOS but those its inventory marks `not run`: `server-sql-postgres`, which needs Docker, and on x86-64 the crypto suites that release.yml also leaves out there ([tests that run on fewer targets](#tests-that-run-on-fewer-targets)). The x86-64 suite runs in two jobs of one build each ([test inventories](#test-inventories)). |
| Build and test (Windows `windows-msvc` and `windows-clang-cl`, shards 1 to 3) | Release, `windows-2022`, `NEURA_TEST_TIMEOUT_SCALE=12`, a 360-minute limit, CTest and the Windows binary layout and core closure checks, in three jobs per preset: shard 1 runs every entry but the slowest crypto suites, and shards 2 and 3 share those ([Windows shards](#test-inventories)). |
| Address and undefined-behavior sanitizers (Linux x86-64, shards 1 to 6) | GCC 14 with `-fsanitize=address,undefined`, without the static launcher or the static dispatcher (`NEURA_STATIC_DISPATCHER=OFF`), with a 1 GiB stack and every time limit multiplied by 6 (`NEURA_TEST_TIMEOUT_SCALE=6`): 5.5 hours per `backend-reference-library-*` entry, 5 hours per `lifetime-programs-*` entry, 3 hours per `decompiler-behavior-*` entry, 2 hours for `program-fuzz`, 1 hour for `expressions-equivalence`, 3 hours per `lifecycle-*` suite, 4 hours for `backend-placement`, every CTest entry except `native-install` and `native-container`. The previous `backend-reference` suite reached its limit, and the job has a 360-minute budget ([known issues](https://github.com/libneura/neura/blob/main/CHANGELOG.md#known-issues)). Each shard builds the same configuration and runs every sixth test by CTest number. |
| Thread sanitizer (Linux x86-64) | GCC 14 with `-fsanitize=thread`, configured as the address-sanitizer job, with `vm.mmap_rnd_bits=28` for ThreadSanitizer's memory layout. It runs the entries that use more than one OS thread: `concurrency-parallel`, `concurrency-parallel-globals`, `concurrency-tiers-*`, `backend-concurrency`, `backend-fleet`, `backend-placement`, `image-fuzz-corpus` (two workers for half its images), `program-fuzz`, `stdlib-concurrent`, and the HTTP fetch (`stdlib-net-http-native-fetch`, `stdlib-http-fetch`) and `server-worker-channel` suites, whose providers start threads: 18 entries, which `check-test-report.py --minimum 18` requires. It sets `NEURA_PROGRAM_FUZZ_TEST_TIMEOUT=1200` as the address-sanitizer shards do, gives `backend-fleet` and `backend-placement` limits of 14,400 and 19,800 seconds (`NEURA_BACKEND_FLEET_TEST_TIMEOUT=2400`, `NEURA_BACKEND_PLACEMENT_TEST_TIMEOUT=3300`, times the scale of 6), and leaves out the server components, so the TLS suites are not registered and not run ([memory-safety case](https://github.com/libneura/neura/blob/main/docs/design/MemorySafety031.md), gap 8). |

The reference evaluator comparison assigns sorted standard library input files to five `backend-reference-library-*` entries. Each entry reports the number of functions compared and the reasons for any missing comparison. Linux Tier 1 enables `NEURA_REFERENCE_PROFILE=1` to record per-file lowering, image preparation, evaluator and NVM durations in its CTest log. The two small reference fixtures have individual entries. Linux Tier 1 also enables `NEURA_DECOMPILER_CORPUS_PROFILE=1` to record lowering and total corpus preparation for each process that uses it.

The sanitizer configuration does not register the seven `backend-generation-vmclock-*` entries, which preload a shim over libc's `open`, `close` and `pread`: interposing libc under the sanitizer runtime is not reliable, and the other configurations run them. The sanitizer job leaves out two tests that cannot hold in its configuration: `native-install` requires a launcher that needs only the C library, and `native-container` rewrites an executable it has just run, which the leak checker's helper process can still hold open. It raises the stack because sanitized frames are several times larger, and `backend-reference-library-*` runs test programs 400 calls deep in an evaluator that recurses on the native stack. It sets `NEURA_TEST_SANITIZERS=1`, which skips `server-host`'s 30 ms keep-alive latency limit, `backend-host`'s locked secret memory check and case 61 of `lifecycle-update` and `lifecycle-doctor`. AddressSanitizer makes `mlock` do nothing. Case 61 (a file system that cannot lock) preloads a `flock` stand-in with `LD_PRELOAD`, which interferes with AddressSanitizer's startup; each suite prints `NOT RUN: case 61` and passes without it, so a green sanitizer job does not cover the no-lock path of the install lease. The `lifetime-programs-*` entries decompile images in this job only where a `.deopt-in` check needs the names. Seven of the programs take about 20 s each to decompile in a Release build. The previous single suite exceeded the job's 360 minutes with all eight decompiles per program enabled. The `decompiler-*` entries run the decompiler under the sanitizers.

Each job uploads its build log and CTest report. The Linux arm64, macOS and Windows jobs check their registered tests and their report against their [inventory](#test-inventories). In the sanitizer jobs a skipped test does not fail the job, so read the report before treating a green job as full coverage of that configuration. A green Tier 2 run is not required to merge a pull request.

## Image fuzz: a campaign with native code

`image-fuzz.yml` runs only when a maintainer starts it, from the Actions tab, with a number of hours (4 by default, at most 5), a first seed, and one focus or all of them in turn. It builds `neura_image_fuzz` and `neura` with the address and undefined-behavior sanitizers on Linux x86-64, makes the seeds with `tests/fuzz/make-seeds.py`, and runs `neura_image_fuzz run --native`, so tier 3 runs as machine code. That is the one configuration where the fuzzer reaches tier 3's code generator. The job uploads every campaign's log, rejections, findings and corpus candidates, and fails if a campaign recorded a finding (see `tests/fuzz/README.md`).

## Native code: the JIT on other platforms

[`jit.yml`](https://github.com/libneura/neura/blob/main/.github/workflows/jit.yml) runs tier 2's native code generator ([native compilation](NVM#native-compilation)) where `--jit=auto` does not enable it yet: Ubuntu 24.04 on arm64 (GCC 14) and macOS 15 on arm64 and x86-64 (Apple Clang). It runs for a pull request that changes `src/jit/` or `src/nvm/`, and when a maintainer starts it with `gh workflow run jit.yml --ref <branch>`. It has a read-only token and no secrets, and it is not required to merge a pull request.

Each job builds `neura` and the backend tests, runs the `jit` and `tier` suites with `NEURA_JIT=on`, runs `scripts/tier-boundary.py --jit off,on`, and captures the extended runtime identity cases at `--tier=0` and with `--jit on` (once more with `NEURA_TIER_EAGER=1`) and compares them byte for byte. When a platform's job passes, `auto` can be extended to it.

## Pages: website deployment

[`pages.yml`](https://github.com/libneura/neura/blob/main/.github/workflows/pages.yml) runs on every push to `main`, and when a maintainer starts it by hand. It builds the [website](https://github.com/libneura/neura/blob/main/docs/Site.md) from `site/` and the documents it lists, and deploys it with GitHub Pages. It does not run for pull requests; Tier 1 checks the site there.

| Job | What it runs | Token permissions |
| --- | --- | --- |
| Build the site | `actions/configure-pages` to read the path the site is served below, `scripts/build-site.py --output _site`, and `actions/upload-pages-artifact` | `contents: read` and `pages: read` |
| Deploy to GitHub Pages | `actions/deploy-pages` on the uploaded artifact, in the `github-pages` environment | `pages: write` and `id-token: write` |

The deploy job is the only job in the repository whose token can write. It checks out nothing and runs no script from the repository: it deploys the artifact that the build job made from a commit on `main`. The `github-pages` environment accepts a deployment from `main` only. That rule is a [repository setting](https://github.com/libneura/neura/blob/main/docs/Site.md#repository-settings-the-site-depends-on), so a workflow file on another branch cannot lift it.

The runs share one concurrency group and a run is not cancelled once it has started, so a deployment finishes before the next one begins.

## Run the checks locally

From the repository root, with the [build dependencies](https://github.com/libneura/neura/blob/main/CONTRIBUTING.md#set-up-a-checkout) installed:

The script needs GnuPG: it verifies the release signatures of OpenSSL and nghttp2 against the keys in `packaging/server-component-keys/`, as well as every archive's SHA-256.

```sh
python3 scripts/test-checks.py
python3 scripts/check-workflows.py
python3 scripts/check-docs.py
python3 scripts/update-stdlib-wiki-api.py --check
python3 scripts/generate-wiki.py --check
python3 scripts/gen-kernels.py --check
python3 scripts/build-site.py --check

sh packaging/build-server-components.sh ~/server-components
cmake -S . -B build -DCMAKE_BUILD_TYPE=Release \
  -DNEURA_ENABLE_SERVER_TLS=ON -DOPENSSL_ROOT_DIR=$HOME/server-components/openssl \
  -DNEURA_ENABLE_SERVER_HTTP2=ON -DNEURA_NGHTTP2_ROOT=$HOME/server-components/nghttp2 \
  -DNEURA_ENABLE_POSTGRES=ON -DNEURA_LIBPQ_SOURCE=$HOME/server-components/postgresql \
  -DNEURA_LIBPQ_BUILD=$HOME/server-components/postgresql \
  -DNEURA_COMPONENT_LICENSES=$HOME/server-components/licenses \
  -DNEURA_SERVER_TEST_OPENSSL=$HOME/server-components/openssl/bin/openssl
cmake --build build --parallel
scripts/check-kernels.sh build
python3 scripts/check-core-closure.py build
NEURA_LIBCLANG_REQUIRED=1 NEURA_USERNS_REQUIRED=1 ctest --test-dir build --parallel 4 --no-tests=error --output-on-failure --output-junit ctest-junit.xml
ctest --test-dir build --show-only=json-v1 > build/ctest-inventory.json
python3 scripts/check-test-inventory.py ran tests/inventory/tier1-linux-x86_64.txt build/ctest-inventory.json build/ctest-junit.xml
python3 scripts/check-test-inventory.py registered tests/inventory/tier1-linux-x86_64.txt build/ctest-inventory.json
```

The first two commands build the configuration of the Tier 1 job; `cmake -S . -B build -DCMAKE_BUILD_TYPE=Release` alone builds without TLS, HTTP/2 and the PostgreSQL provider, which leaves out their tests (`server-sql-postgres` also needs Docker). To check only the documentation examples, run `python3 scripts/check-doc-examples.py --neura build/neura`, or `python3 scripts/check-doc-examples.py --directives-only` to check the directives without a compiler.

The scripts need Python 3 and Git, and use no packages outside the Python standard library. `check-docs.py` reads the Markdown files that Git tracks, so `git add` a new page before checking it. It does not use the network: links to other websites are listed with `--list-external` and are not fetched.

From a Visual Studio 2022 developer PowerShell with the [Windows build prerequisites](https://github.com/libneura/neura/blob/main/docs/design/Windows030.md#toolchain-and-build) installed, run:

```powershell
cmake --preset windows-msvc -DNEURA_TEST_TIMEOUT_SCALE=12
cmake --build --preset windows-msvc
python scripts/check-windows-binaries.py build-windows-msvc
python scripts/check-core-closure.py build-windows-msvc
ctest --preset windows-msvc --parallel 6 --output-on-failure
```

The Windows CI jobs add build and test logs and use `NEURA_LIBCLANG_REQUIRED=1` with a supported Visual Studio libclang. A local Smart App Control block on an unsigned executable or DLL leaves the test unverified on that machine. Record the block and use the `windows-2022` CI result for that check.

## Tier 3: release qualification

[`release.yml`](https://github.com/libneura/neura/blob/main/.github/workflows/release.yml) runs for a `v*` tag, and by hand for a branch as a trial that publishes nothing. On Linux and macOS it builds the pinned server components, packs three archives per target, and runs [`packaging/qualify.sh`](https://github.com/libneura/neura/blob/main/packaging/qualify.sh) on a second runner. On x86-64 macOS the suite runs in two jobs of one build each, `Build and test (x86_64-apple-darwin)` (shard 1, which also packs the archives) and `Build and test (x86_64-apple-darwin, shard 2 of 2)` (see [macOS x86-64 shards](#test-inventories)), and the publishing job needs both. Qualification (`qualify`) uses the archives of the build job and starts when that job ends. On Windows it builds the SDK and runtime archives with `windows-release` and runs [`packaging/qualify.py`](https://github.com/libneura/neura/blob/main/packaging/qualify.py) on a second `windows-2022` runner. The archives hold stripped binaries: the build job installs with `cmake --install --strip`, which keeps only the dynamic symbols, and on macOS signs again (ad hoc) any file whose signature stripping invalidated. On Windows the symbols stay in PDBs that are CI artifacts and never installed. On Linux and macOS the build job also packs the same build unstripped into a scratch directory, never uploaded, and prints each file's and archive's size before and after stripping and the ten largest members of each archive into `sizes.txt` (part of the build's evidence). The publishing job runs in the protected `release` environment after a maintainer approves it. The [release process](ReleaseProcess) describes the individual checks and Windows exceptions.

### Time limits

Every test's CTest time limit is set for a developer machine with the x86-64 JIT. The CMake cache variable `NEURA_TEST_TIMEOUT_SCALE` (a whole number, 1 by default) multiplies each limit, including CTest's default of 1,500 seconds for a test without one, and is passed to each test in its environment. `release.yml` sets it per target in its `timeout-scale` matrix value: 3 on x86-64 Linux, 12 on arm64 Linux and both macOS targets, where pure-Neura code runs without the JIT on runners with 3 or 4 cores. Tier 2's arm64 Linux and macOS jobs use the same scale of 12 and the same 360-minute limit; its sanitizer jobs use a scale of 6 and the same limit. The build job's limit is 360 minutes, the most a hosted runner allows. Tier 1's build and test job runs the same suite on the same x86-64 Linux runner with a scale of 3 and a limit of 120 minutes; its tests take about 55 minutes there. The longest tests carry a CTest `COST`, so `ctest --parallel` starts them first, and the SLH-DSA signing files of `stdlib-crypto-pqc` run as entries of their own (`stdlib-crypto-pqc-slh-dsa-sign-fast`, `-sha2-small`, and `-shake-128s`, `-shake-192s` and `-shake-256s`, one per small SHAKE parameter set), so that area is not one entry of hours without the JIT. On Windows, where they run on the interpreter, these five files run optimized once instead of twice (`WINDOWS_SINGLE_OPTIMIZED_RUN` in `tests/stdlib/area.cmake`); Linux and macOS still run them twice and compare the two runs' step counts.

### Tests that run on fewer targets

| Test or case | Where it runs | Why, and where the same code is covered |
| --- | --- | --- |
| `server-sql-postgres` | Linux | The PostgreSQL servers it starts run in Docker, which the macOS runners lack. Qualification check 15 checks that the provider is present in the Linux and macOS archives. No Windows build has the provider yet: `cmake/windows/` has no `neura_windows_postgres` hook, so `NEURA_ENABLE_POSTGRES` cannot be set there. On Windows `server-sql` checks the refusal of a `postgresql://` pool, and the provider's Winsock socket boundary in `src/sql/postgres_connection.cpp` is compiled only when the provider is, so no Windows CI job builds or runs it. |
| `stdlib-crypto-advanced`, `stdlib-crypto-asymmetric`, `stdlib-crypto-pqc` and their parts (`stdlib-crypto-pqc-slh-dsa-sign-*`, `stdlib-crypto-asymmetric-*`, `stdlib-crypto-advanced-*`) | Every target but x86-64 macOS; on Windows in shards of their own (Tier 1 and Tier 2 shards 3 and 4 or 2 and 3, and the release `crypto-windows` jobs) | Windows has no JIT, and on the interpreter `stdlib-crypto-asymmetric` alone ran for 127 minutes on arm64 macOS, more than a quarter of the suite's 494 test-minutes; the Windows interpreter is the same code, built by MSVC. Without the JIT each takes hours on the Intel runner, which ran the crypto suites five to six times slower than the arm one in release trial 21. There `stdlib-crypto-advanced` was still running when the job reached its 360-minute limit, after every other test had passed; it took 3,034 s on arm macOS and 2,618 s on arm Linux. They are pure Neura code with no host services, so the arm64 macOS run (same compiler, C++ library and interpreter, without the JIT) and the x86-64 Linux run (same processor architecture) cover what they test; that is an inference, not a run on x86-64 macOS. |
| `backend-host` | Linux and macOS | Its cases drive the host services with POSIX sockets, processes and files, and the file holds no case on Windows, so CMake does not register it there. The service code it checks is shared with Windows; on Windows the platform layer under it runs in `platform-file`, `platform-socket`, `platform-process` and `platform-environment`, and the services themselves run end to end in `stdlib-file`, `stdlib-fs`, `stdlib-host`, `stdlib-net-socket`, `stdlib-environment` and `stdlib-clock`. That is coverage through other entries, not a run of these cases on Windows. |
| `server-host`: `test_refused_assignment` | Linux | Its test hook refuses the Assign with `shutdown(SHUT_RD)`, which makes the host's send fail on Linux only; on macOS the send succeeds and the request ends at its deadline. The retry it checks is the host's own code, the same on every system, and runs on both Linux targets. |
| `server-host`: `test_dead_ready_worker`, `test_zygote_restart`, `test_process_bound`, the zygote cases | Linux | They read `/proc` or use the worker zygote, which is Linux-only ([server host](Server-Host)). |
| POSIX `service-*` suites, the ELF launcher suites (`native-build`, `native-run`, `native-container`, `native-policy`, `native-install`, `native-c-import`) | Linux | The POSIX service suites read `/proc` and use `memfd_create`. The Windows service has separate tests. macOS has no native launcher. Windows runs its PE launcher in the `native-pe-*` entries instead ([standalone executables](Standalone)), and release qualification check 7 builds and runs one from the installed SDK. |
| TLS and HTTP/2 cases | Linux and macOS as applicable, and Windows in the TLS and HTTP/2 job and the release workflow | The `windows-msvc` jobs of Tier 1 and Tier 2 configure without TLS and HTTP/2. The job [above](#windows-tls-crypto-coverage-and-the-ebpf-job) and the release workflow's `windows-release` build link them. |
| `stdlib-crypto-core-lock`, `stdlib-crypto-core-generic-lock` | Linux and Windows | They need a locked-buffer provider that keeps the buffer out of core dumps and forked children; `tests/stdlib/crypto-core/locked-supported.py` finds none on macOS and skips them, so the macOS inventories mark them `not run`. |
| Desktop host cases (`desktop-*`) | Windows (Tier 1) | Only Tier 1's Windows job provisions the locked Electron engine. No Linux or macOS job, and no `release.yml` job, configures `NEURA_DESKTOP_ENGINE`, so the suite is not registered there; it runs on Linux only by hand, under `xvfb-run`. |

`scripts/check-repository-settings.py` is not part of Tier 1. It compares the repository's GitHub settings with the files in `.github/settings` and needs a signed-in `gh`; see [repository settings](RepositorySettings).

### Test inventories

Tier 1's Linux and Windows configurations and Tier 2's Linux arm64, macOS and Windows configurations each have an expected inventory, [`tests/inventory/<configuration>.txt`](https://github.com/libneura/neura/tree/main/tests/inventory): the exact set of entries that configuration registers, one name per line. A line `name | not run: <reason>` registers an entry that the configuration's job leaves out, with the reason. [`scripts/check-test-inventory.py`](https://github.com/libneura/neura/blob/main/scripts/check-test-inventory.py) checks two things after the tests have run, so that a difference does not hide the results:

- `registered` compares the configured `ctest --show-only=json-v1` listing with the inventory and fails on a name missing from either side. A test cannot disappear unnoticed behind a minimum count, and a new test must be added to the inventory.
- `ran` reads the CTest JUnit report and fails unless it holds exactly the selected entries (the inventory less its `not run` lines, or the job's shard of them), plus the fixture setups such as `stdlib-install` that CTest adds for them, and each of them ran and passed. A skipped entry is reported with the first line of its output that starts with `SKIP:`.

The job runs `ctest -R` with the expression that `select` prints, so the `not run` lines are the only list of left-out entries. `update` rewrites an inventory from a listing, keeping its comments and reasons, and prints each name it adds or removes for review.

After Configure, Tier 1's Linux and Windows jobs, Tier 2's Linux arm64, macOS and Windows jobs, the release build jobs and the Native code jobs save the listing in `ctest-inventory.json` beside the CTest report and upload it with the job's other evidence. That step cannot stop the job: a failure leaves the file out with a warning, and the `registered` check then fails. The release build jobs still check `--minimum` floors, except the two x86-64 macOS shards, which check their report with `ran` against the job's own listing. The sanitizer jobs check no floor until their configurations have inventories.

**Windows shards.** Tier 1's Windows suite runs in four jobs of one build each. `select --shards 4 --dedicated-shards 2 --shard N` spreads the entries matching `--dedicated` (the `stdlib-crypto-asymmetric`, `-advanced` and `-pqc` entries, which had never run on Windows before 0.3.1) over shards 3 and 4, and the others over shards 1 and 2, by the weights in [`tests/inventory/windows-weights.txt`](https://github.com/libneura/neura/blob/main/tests/inventory/windows-weights.txt), largest first, each to the lighter shard of its group. The crypto shards run four entries at a time, one per processor. Tier 2 runs the same split with one shard for the other entries (`--shards 3`), and `release.yml` runs the crypto entries in two `crypto-windows` jobs beside its Windows build job, taking the set from the configuration's own listing. The weights are seconds on the `windows-2022` runner, each marked `measured` from a CI run's CTest times or estimated with its basis; an entry without a weight counts 10 seconds. The assignment depends only on the inventory and the weights, so the jobs run every entry once between them. Any shard that takes more than 300 minutes in CI is split again. A CTest `COST` only orders the entries within a job. Each Windows shard passes `ctest --stop-time` 340 minutes after the job started, so tests still running then are stopped and the report is written, checked and uploaded within the job's 360-minute limit.

**macOS x86-64 shards.** Tier 2's macOS x86-64 suite runs in two jobs of one build each, `select --shards 2 --shard N` with the weights in [`tests/inventory/macos-x86_64-weights.txt`](https://github.com/libneura/neura/blob/main/tests/inventory/macos-x86_64-weights.txt), which are CTest's times from one unsharded job. The `macos-15-intel` runner's speed varies by a factor of two between jobs: the unsharded job took 2 hours 49 minutes for the suite once and did not finish it inside the 360-minute limit the next time. `release.yml` runs the same split with the same weights, taking the set from the job's own listing, as its `crypto-windows` jobs do, because the release configuration has no inventory: `select build/ctest-inventory.json --shards 3 --dedicated-shards 1 --shard N --dedicated <the job's exclude pattern>`. The entries that the exclude pattern matches are the dedicated third shard, which no job runs, and the others are spread over shards 1 and 2, so the two shards between them run every other registered entry exactly once, the set that the job's former `ctest -E` selected. The `Build and test (x86_64-apple-darwin)` job runs shard 1 and the `build-macos-x86-64-shard-2` job (`Build and test (x86_64-apple-darwin, shard 2 of 2)`) runs shard 2, each with a `ran` check. Only shard 1 packs and uploads the archives; shard 2 uploads its own evidence, `evidence-build-x86_64-apple-darwin-shard-2`. The arm64 job runs the whole suite.

**Splits.** An area of the standard library tests can run its largest files as entries of their own (`stdlib-<area>-<file>`, through `ONLY_FILE` and `SKIP_FILES` in `CMakeLists.txt`), chosen by their step counts in a CI log, which are the same on every target. The area entry keeps its other files, its traps and its programs, so a new file is still tested.

## Workflow rules

`scripts/check-workflows.py` requires every workflow to:

- Pin each action and reusable workflow from another repository to a full commit hash, with the release it corresponds to in a comment, and pin each `docker://` image to a digest. A tag or branch name can be moved to different code after review.
- Declare top-level `permissions` with only the scopes the workflow needs, and never `write-all`.
- Declare top-level `concurrency`. Tier 1 uses it to cancel a pull request's run when a newer commit replaces it.
- Give every job `timeout-minutes`.
- Pass `persist-credentials: false` to `actions/checkout`, so the job's token is not left in the checkout for later steps to read.
- Avoid the `pull_request_target` and `workflow_run` triggers. They run with the base repository's credentials, and a workflow that then checks out or builds a pull request's code gives that code those credentials.

A workflow that runs code from a pull request holds no secrets and a read-only token. Tier 1 is such a workflow: the `pull_request` trigger gives a pull request from a fork a read-only token and no secrets, whatever the workflow file requests. [Pages](#pages-website-deployment) holds the repository's only write permissions and never runs for a pull request.
