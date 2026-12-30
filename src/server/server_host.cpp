// neura-server-host: the native host of a server image (docs/design/Backend030.md,
// "The server host and request workers"). It owns the listeners, TLS, the
// HTTP wire and the request workers. Server handlers run in workers. The
// optional web renderer runs a fresh UI-only worker process for the first frame.

#include "cli/http_client_options.hpp"
#include "cli/tool.hpp"
#include "nvm/blocking_pool.hpp"
#include "nvm/scheduler_config.hpp"
#include "nvm/tier1.hpp"
#include "nvr/format.hpp"
#include "platform/text.hpp"
#include "runner/runner.hpp"
#include "nvm/credential_headers.hpp"
#include "server/http_listener.hpp"
#include "server/page_render.hpp"
#include "server/process_confinement.hpp"
#include "server/prepared_mux_worker.hpp"
#ifdef __linux__
#include "server/prepared_mux_supervisor.hpp"
#include "server/http_admission.hpp"
#include "server/http_reactor.hpp"
#include "server/http_writer_bridge.hpp"
#endif
#include "server/json_line.hpp"
#include "server/request_worker.hpp"
#include "server/sessions.hpp"
#include "server/slot_pool.hpp"
#include "server/sql_host.hpp"
#include "server/web_bundle.hpp"
#include "server/worker_arena.hpp"
#include "server/worker_calls.hpp"
#include "server/worker_messages.hpp"
#include "server/worker_zygote.hpp"
#include "util/detached_thread.hpp"
#include "util/sha256.hpp"

#include <algorithm>
#include <array>
#include <atomic>
#include <cerrno>
#include <charconv>
#include <condition_variable>
#include <csignal>
#include <cstdlib>
#include <cstring>
#include <deque>
#include <list>
#include <fstream>
#include <future>
#include <iostream>
#include <limits>
#include <map>
#include <mutex>
#include <new>
#include <optional>
#include <random>
#include <set>
#include <sstream>
#include <stdexcept>
#include <string>
#include <system_error>
#include <thread>
#include <vector>

#include "platform/environment.hpp"
#include "platform/blocking_hook.hpp"
#include "platform/host_memory.hpp"

#ifdef _WIN32
// The Windows host (docs/design/Windows030.md, W27): workers start with exec
// through platform::Process, every worker is in one job, and every pollable
// is a socket that WSAPoll waits on.
#include "platform/console.hpp"
#include "platform/environment.hpp"
#include "platform/error.hpp"
#include "platform/process.hpp"
#include "platform/self.hpp"
#include "platform/socket.hpp"
#include "platform/windows.hpp"
#else
#include <fcntl.h>
#include <poll.h>
#include <spawn.h>
#include <sys/resource.h>
#include <sys/socket.h>
#include <sys/wait.h>
#include <unistd.h>
#endif

#ifdef __linux__
#include <sched.h>
#include <sys/epoll.h>
#include <sys/syscall.h>
#endif

#ifdef __APPLE__
#include <mach-o/dyld.h>
#endif

#ifndef _WIN32
extern char** environ;
#endif

namespace {

namespace fs = std::filesystem;
using namespace neura::server;
using namespace std::chrono_literals;
using worker::Channel;
using worker::Clock;
using worker::FrameKind;

constexpr std::string_view usage =
    "usage: neura-server-host [options] <image.nvr>\n"
    "\n"
    "Serves a server image over HTTP/1.1, and HTTP/2 in builds with it (docs/runtime/ServerHost.md).\n"
#ifdef __linux__
    "Experimental Linux trusted App mode (first argument only):\n"
    "  --experimental-prepared-app <sha256> --listen 127.0.0.1:PORT [limits] <image.nvr>\n"
#endif
    "Each request runs in a fresh worker process that executes the whole image once.\n"
    "\n"
    "  --listen <address>:<port>      plain HTTP listener (repeatable; port 0 asks for one)\n"
    "  --local-hosts                  answer only Host 127.0.0.1, localhost or [::1] with a listener's port\n"
    "  --web-bundle <directory>       serve this verified web bundle alongside the API\n"
    "  --web-render                   render the first page commit on the server\n"
    "  --web-digest <sha256>          require the specified web manifest digest\n"
    "  --tls-listen <address>:<port>  HTTPS listener; needs --cert and --key (repeatable)\n"
#ifdef _WIN32
    "  --cert <file> --key <file>     PEM certificate chain and private key, reread on --reload\n"
#else
    "  --cert <file> --key <file>     PEM certificate chain and private key, reread on SIGHUP\n"
#endif
    "  --no-http2                     TLS listeners offer only http/1.1 (default: h2 and http/1.1)\n"
    "  --h2c                          plain listeners also accept HTTP/2 with prior knowledge\n"
    "  --max-streams N                S-14, concurrent HTTP/2 streams per connection (default 100)\n"
    "  --admin-listen <address>:<port> admin listener for GET /livez, /readyz and /metrics\n"
    "                                 (default: none; give it a loopback address)\n"
    "  --config <key>=<value>         a configuration value for neura.app.config (repeatable)\n"
    "  --config-file <file>           key=value lines; # starts a comment\n"
    "  --config-env-prefix <prefix>   environment variables <prefix><key> override both\n"
    "  --max-workers N                S-1, workers running at once (default 8, at most 1024)\n"
    "  --ready-workers N              S-2, started workers waiting for a request (default 2)\n"
    "  --worker-requests N            requests per worker, with a fresh VM each time (default 1)\n"
    "  --max-queue N                  S-3, requests waiting for a worker (default 64)\n"
    "  --max-connections N            S-4 (default 1024)\n"
    "  --max-head-bytes N             S-5 (default 16384)\n"
    "  --max-body-bytes N             S-6 (default 1048576)\n"
    "  --max-response-bytes N         S-7 (default 8388608)\n"
    "  --request-timeout SECONDS      S-8 (default 30)\n"
    "  --body-idle-timeout SECONDS    S-15, longest wait for a request body byte; past it, 408 (default 10)\n"
    "  --min-body-rate BYTES          S-15, slowest request body, bytes a second of waiting after the\n"
    "                                 first idle timeout; past it, 408 (default 1024; 0 turns it off)\n"
    "  --max-client-workers N         S-16, S-1 slots one client address may hold (default: half of S-1)\n"
    "  --drain-timeout SECONDS        S-12 drain (default 30)\n"
    "  --max-steps N                  NVM steps one request's execution may take (default 100000000);\n"
    "                                 past it the execution traps and the request is answered 500\n"
    "  --worker-tier 0|1|2            highest execution tier of a worker (default: the runner's, 2)\n"
    "  --worker-jit off|on|auto       native compilation of a worker's tier-2 regions (default auto)\n"
    "  --worker-start zygote|exec     fork workers from a process that loaded the image once (zygote,\n"
    "                                 the default on Linux), or start each with exec\n"
    "  --scheduler auto|reference|parallel NVM task scheduler (default auto)\n"
    "  --scheduler-workers N          workers for auto or parallel (default: CPU/cgroup auto)\n"
    "  --service-mode standard|multicore  host service profile (default standard)\n"
    "  --isolation process|in-process isolate each request in a worker process (default) or in-process\n"
#ifdef __linux__
    "  --in-process-executors N|auto  with --isolation=in-process, serve plain HTTP/1.1 connections from N\n"
    "                                 event loops (auto: one per CPU) instead of a thread each (default 0: off)\n"
#endif
    "  --snapshot-init off|auto|require  reuse verified shared image/tier initialization (default auto)\n"
    "  --allow-fs[=prefix,...], --allow-net, --allow-env\n"
    "  --allow-http-client[=origin,...], --deny-http-client\n"
    "                                 grant the workers that group (default: none)\n"
    "  --record-dir <directory>       record each request's host requests to <id>.trace\n"
    "  --sql-pool <name>=<url>        an SQL pool: sqlite:<path> or postgresql://... (repeatable);\n"
    "                                 settings and passwords are sql.<name>.* configuration keys\n"
    "  --no-startup-check             skip the startup check request\n"
    "\n"
    "neura-server-host migrate [options] <image.nvr> applies the pools' pending migrations and exits.\n"
#ifdef _WIN32
    "Ctrl+C and Ctrl+Break (and closing the console) drain and exit; neura-server-host --reload <pid>\n"
    "makes the host with that process identifier reread the TLS files.\n";
#else
    "SIGTERM and SIGINT drain and exit; SIGHUP reloads the TLS files.\n";
#endif

// ---------------------------------------------------------------------------
// Options

struct HostOptions {
    fs::path image;
    std::optional<fs::path> web_bundle;
    std::optional<neura::project::Sha256Digest> web_digest;
    bool web_dev = false;
    bool web_render = false;
    // --local-hosts (neura dev): only a loopback Host is answered.
    bool local_hosts = false;
    std::vector<http::ListenEndpoint> endpoints;
    std::vector<http::ListenEndpoint> admin_endpoints;
    std::optional<fs::path> certificate;
    std::optional<fs::path> key;
    std::map<std::string, std::string, std::less<>> config;
    std::optional<std::string> env_prefix;
    std::size_t max_workers = 8;
    std::size_t ready_workers = 2;
    std::size_t worker_requests = 1;
    std::size_t max_queue = 64;
    // S-16: S-1 slots one client address may hold; unset, half of S-1,
    // rounded up.
    std::optional<std::size_t> client_workers;
    http::ListenerLimits limits;
    std::chrono::seconds drain_timeout{30};
    std::chrono::seconds grace{5};
    neura::nvm::Capabilities capabilities;
    std::optional<fs::path> record_directory;
    bool startup_check = true;
    bool h2c = false;
    std::optional<std::uint64_t> max_steps;
    std::optional<std::uint8_t> worker_tier;
    std::optional<std::string> worker_jit;
    // SQL pools (docs/runtime/Sql.md): --sql-pool values; the sql.* keys
    // move from `config` to the pools and never reach a worker.
    std::vector<std::string> sql_pools;
    fs::path config_base = fs::current_path();
    bool migrate_only = false;
    bool zygote = zygote_supported();
    bool explicit_start = false;
    // Environment variables that hold the host's secrets (the variables the
    // pools' password_env settings name, and PG* with a PostgreSQL pool):
    // never passed to a worker, and never read through Context.config.
    std::set<std::string, std::less<>> secret_env;
    bool postgres = false;
    // TLS keys or SQL pools (with their passwords) are loaded: no core files.
    bool holds_secrets = false;
    neura::nvm::SchedulerMode scheduler_mode = neura::nvm::SchedulerMode::Auto;
    bool scheduler_explicit = false;
    std::size_t scheduler_workers = 0;
    enum class ServiceMode { Standard, Multicore } service_mode = ServiceMode::Standard;
    enum class IsolationMode { Process, InProcess } isolation = IsolationMode::Process;
    // Event loops for plain HTTP/1.1 connections in in-process mode; 0 gives
    // every connection a thread.
    std::size_t executors = 0;
    enum class SnapshotInitMode { Off, Auto, Require } snapshot_init = SnapshotInitMode::Auto;
};

std::uint64_t parse_count(std::string_view option, std::string_view text, std::uint64_t low, std::uint64_t high) {
    std::uint64_t value = 0;
    const auto [end, error] = std::from_chars(text.data(), text.data() + text.size(), value);
    if (error != std::errc{} || end != text.data() + text.size() || value < low || value > high) {
        throw std::runtime_error(std::string(option) + " expects a number from " + std::to_string(low) + " to " +
                                 std::to_string(high));
    }
    return value;
}

http::ListenEndpoint parse_endpoint(std::string_view option, std::string_view text) {
    const auto colon = text.rfind(':');
    if (colon == std::string_view::npos || colon == 0) {
        throw std::runtime_error(std::string(option) + " expects <address>:<port>, such as 127.0.0.1:8080");
    }
    auto address = std::string(text.substr(0, colon));
    if (address.size() > 2 && address.front() == '[' && address.back() == ']') address = address.substr(1, address.size() - 2);
    http::ListenEndpoint endpoint;
    endpoint.address = std::move(address);
    endpoint.port = static_cast<std::uint16_t>(parse_count(option, text.substr(colon + 1), 0, 65535));
    return endpoint;
}

void read_config_file(const fs::path& path, HostOptions& options) {
#ifdef _WIN32
    const auto display = neura::platform::utf8_path(path);
#else
    const auto display = path.string();
#endif
    std::ifstream input(path);
    if (!input) throw std::runtime_error("cannot read the configuration file " + display);
    std::string line;
    std::size_t number = 0;
    while (std::getline(input, line)) {
        ++number;
        if (!line.empty() && line.back() == '\r') line.pop_back();
        const auto first = line.find_first_not_of(" \t");
        if (first == std::string::npos || line[first] == '#') continue;
        const auto equals = line.find('=');
        if (equals == std::string::npos || equals == first) {
            throw std::runtime_error(display + ":" + std::to_string(number) + ": expected key=value");
        }
        auto key = line.substr(first, equals - first);
        while (!key.empty() && (key.back() == ' ' || key.back() == '\t')) key.pop_back();
        options.config[key] = line.substr(equals + 1);
    }
}

#ifdef __linux__
// The CPUs this process may run on.
std::size_t available_processors() {
    cpu_set_t allowed;
    CPU_ZERO(&allowed);
    if (::sched_getaffinity(0, sizeof allowed, &allowed) != 0) return std::max(1u, std::thread::hardware_concurrency());
    return static_cast<std::size_t>(std::max(1, CPU_COUNT(&allowed)));
}
#endif

HostOptions read_options(int argc, char** argv) {
    HostOptions options;
    std::vector<std::string> config_values;
    std::vector<fs::path> config_files;
    std::vector<std::size_t> tls_endpoints;
    const auto value_of = [&](int& i, std::string_view arg, std::string_view name) -> std::string {
        if (arg.size() > name.size() && arg[name.size()] == '=') return std::string(arg.substr(name.size() + 1));
        if (i + 1 >= argc) throw std::runtime_error(std::string(name) + " expects a value");
        return argv[++i];
    };
    const auto is = [](std::string_view arg, std::string_view name) {
        return arg == name || (arg.starts_with(name) && arg.size() > name.size() && arg[name.size()] == '=');
    };
    for (int i = 1; i < argc; ++i) {
        const std::string_view arg = argv[i];
        if (arg == "--help" || arg == "-h") {
            std::cout << "neura-server-host: the host that neura serve starts ("
                      << neura::tool::component_name(neura::tool::Component::Core) << ")\n"
                      << usage;
            std::exit(0);
        } else if (is(arg, "--web-bundle")) {
            if (options.web_bundle) throw std::runtime_error("only one --web-bundle may be served");
            options.web_bundle = neura::platform::path_from_utf8(value_of(i, arg, "--web-bundle"));
            if (options.web_bundle->empty()) throw std::runtime_error("--web-bundle expects a directory");
        } else if (is(arg, "--web-digest")) {
            if (options.web_digest) throw std::runtime_error("only one --web-digest may be given");
            options.web_digest = neura::project::Sha256Digest::parse(value_of(i, arg, "--web-digest"));
            if (!options.web_digest) throw std::runtime_error("--web-digest expects a SHA-256 digest");
        } else if (arg == "--web-render") {
            options.web_render = true;
        } else if (arg == "--local-hosts") {
            options.local_hosts = true;
        } else if (arg == "--web-dev") {
            options.web_dev = true;
        } else if (is(arg, "--listen")) {
            options.endpoints.push_back(parse_endpoint("--listen", value_of(i, arg, "--listen")));
        } else if (is(arg, "--tls-listen")) {
            tls_endpoints.push_back(options.endpoints.size());
            options.endpoints.push_back(parse_endpoint("--tls-listen", value_of(i, arg, "--tls-listen")));
        } else if (is(arg, "--admin-listen")) {
            options.admin_endpoints.push_back(parse_endpoint("--admin-listen", value_of(i, arg, "--admin-listen")));
        } else if (is(arg, "--cert")) {
            options.certificate = neura::platform::path_from_utf8(value_of(i, arg, "--cert"));
        } else if (is(arg, "--key")) {
            options.key = neura::platform::path_from_utf8(value_of(i, arg, "--key"));
        } else if (is(arg, "--config")) {
            config_values.push_back(value_of(i, arg, "--config"));
        } else if (is(arg, "--config-file")) {
            config_files.push_back(neura::platform::path_from_utf8(value_of(i, arg, "--config-file")));
        } else if (is(arg, "--config-env-prefix")) {
            options.env_prefix = value_of(i, arg, "--config-env-prefix");
        } else if (is(arg, "--max-workers")) {
            options.max_workers = parse_count(arg, value_of(i, arg, "--max-workers"), 1, 1024);
        } else if (is(arg, "--ready-workers")) {
            options.ready_workers = parse_count(arg, value_of(i, arg, "--ready-workers"), 0, 64);
        } else if (is(arg, "--worker-requests")) {
            options.worker_requests = parse_count(arg, value_of(i, arg, "--worker-requests"), 1, 1000000);
        } else if (is(arg, "--max-queue")) {
            options.max_queue = parse_count(arg, value_of(i, arg, "--max-queue"), 0, 65536);
        } else if (is(arg, "--max-connections")) {
            options.limits.connections = parse_count(arg, value_of(i, arg, "--max-connections"), 1, 1'000'000);
        } else if (is(arg, "--max-head-bytes")) {
            options.limits.http.request.head_bytes =
                parse_count(arg, value_of(i, arg, "--max-head-bytes"), 1024, 1024 * 1024);
        } else if (is(arg, "--max-body-bytes")) {
            options.limits.http.request.body_bytes =
                parse_count(arg, value_of(i, arg, "--max-body-bytes"), 0, 1024ull * 1024 * 1024);
        } else if (is(arg, "--max-response-bytes")) {
            options.limits.http.response_bytes =
                parse_count(arg, value_of(i, arg, "--max-response-bytes"), 0, 1024ull * 1024 * 1024);
        } else if (is(arg, "--request-timeout")) {
            options.limits.http.request_timeout =
                std::chrono::seconds(parse_count(arg, value_of(i, arg, "--request-timeout"), 1, 3600));
        } else if (is(arg, "--body-idle-timeout")) {
            options.limits.http.body_idle_timeout =
                std::chrono::seconds(parse_count(arg, value_of(i, arg, "--body-idle-timeout"), 1, 3600));
        } else if (is(arg, "--min-body-rate")) {
            options.limits.http.min_body_rate = parse_count(arg, value_of(i, arg, "--min-body-rate"), 0, 1024ull * 1024 * 1024);
        } else if (is(arg, "--max-client-workers")) {
            options.client_workers = parse_count(arg, value_of(i, arg, "--max-client-workers"), 1, 1024);
        } else if (is(arg, "--drain-timeout")) {
            options.drain_timeout = std::chrono::seconds(parse_count(arg, value_of(i, arg, "--drain-timeout"), 0, 3600));
        } else if (is(arg, "--worker-tier")) {
            options.worker_tier = static_cast<std::uint8_t>(parse_count(arg, value_of(i, arg, "--worker-tier"), 0, 2));
        } else if (is(arg, "--worker-jit")) {
            auto mode = value_of(i, arg, "--worker-jit");
            if (mode != "off" && mode != "on" && mode != "auto") throw std::runtime_error("--worker-jit expects off, on or auto");
            options.worker_jit = std::move(mode);
        } else if (is(arg, "--worker-start")) {
            const auto mode = value_of(i, arg, "--worker-start");
            if (mode != "zygote" && mode != "exec") throw std::runtime_error("--worker-start expects zygote or exec");
            if (mode == "zygote" && !zygote_supported()) {
                throw std::runtime_error("--worker-start zygote needs Linux");
            }
            options.explicit_start = true;
            options.zygote = mode == "zygote";
        } else if (is(arg, "--scheduler")) {
            const auto mode = value_of(i, arg, "--scheduler");
            const auto parsed = neura::nvm::parse_scheduler_mode(mode);
            if (!parsed) throw std::runtime_error("--scheduler expects auto, reference, or parallel");
            options.scheduler_mode = *parsed;
            options.scheduler_explicit = true;
        } else if (is(arg, "--scheduler-workers")) {
            options.scheduler_workers = parse_count(arg, value_of(i, arg, "--scheduler-workers"), 1, 1024);
        } else if (is(arg, "--service-mode")) {
            const auto mode = value_of(i, arg, "--service-mode");
            if (mode == "standard") options.service_mode = HostOptions::ServiceMode::Standard;
            else if (mode == "multicore") options.service_mode = HostOptions::ServiceMode::Multicore;
            else throw std::runtime_error("--service-mode expects standard or multicore");
        } else if (is(arg, "--isolation")) {
            const auto mode = value_of(i, arg, "--isolation");
            if (mode == "process") options.isolation = HostOptions::IsolationMode::Process;
            else if (mode == "in-process") options.isolation = HostOptions::IsolationMode::InProcess;
            else throw std::runtime_error("--isolation expects process or in-process");
#ifdef __linux__
        } else if (is(arg, "--in-process-executors")) {
            const auto count = value_of(i, arg, "--in-process-executors");
            options.executors = count == "auto" ? available_processors()
                                                : parse_count("--in-process-executors", count, 0, 256);
#endif
        } else if (is(arg, "--snapshot-init")) {
            const auto mode = value_of(i, arg, "--snapshot-init");
            if (mode == "off") options.snapshot_init = HostOptions::SnapshotInitMode::Off;
            else if (mode == "auto") options.snapshot_init = HostOptions::SnapshotInitMode::Auto;
            else if (mode == "require") options.snapshot_init = HostOptions::SnapshotInitMode::Require;
            else throw std::runtime_error("--snapshot-init expects off, auto, or require");
        } else if (is(arg, "--max-steps")) {
            options.max_steps = parse_count(arg, value_of(i, arg, "--max-steps"), 1, std::uint64_t{1} << 62);
        } else if (arg == "--allow-fs") {
            options.capabilities.fs = true;
            options.capabilities.fs_prefixes.clear();
        } else if (arg.starts_with("--allow-fs=")) {
            options.capabilities.fs = true;
            std::string list(arg.substr(11));
            std::stringstream stream(list);
            std::string prefix;
            while (std::getline(stream, prefix, ',')) {
                if (!prefix.empty()) options.capabilities.fs_prefixes.push_back(prefix);
            }
        } else if (arg == "--allow-net") {
            options.capabilities.net = true;
        } else if (neura::cli::parse_http_client_option(arg, options.capabilities)) {
            continue;
        } else if (arg == "--allow-env") {
            options.capabilities.env = true;
        } else if (is(arg, "--record-dir")) {
            options.record_directory = fs::absolute(neura::platform::path_from_utf8(value_of(i, arg, "--record-dir")));
        } else if (arg == "--no-startup-check") {
            options.startup_check = false;
        } else if (is(arg, "--sql-pool")) {
            options.sql_pools.push_back(value_of(i, arg, "--sql-pool"));
        } else if (i == 1 && arg == "migrate") {
            options.migrate_only = true;
        } else if (arg == "--no-http2") {
            options.limits.http.http2.tls = false;
        } else if (arg == "--h2c") {
            options.h2c = true;
            options.limits.http.http2.cleartext = true;
        } else if (is(arg, "--max-streams")) {
            options.limits.http.http2.max_concurrent_streams =
                static_cast<std::uint32_t>(parse_count(arg, value_of(i, arg, "--max-streams"), 1, 1000));
        } else if (arg.starts_with('-')) {
            throw std::runtime_error("unknown option: " + std::string(arg) + "\n" + std::string(usage));
        } else if (!options.image.empty()) {
            throw std::runtime_error("neura-server-host takes one image");
        } else {
            options.image = fs::absolute(neura::platform::path_from_utf8(arg));
        }
    }
    if (options.image.empty()) throw std::runtime_error(std::string(usage));
#if defined(_WIN32) && !defined(NEURA_SERVER_TLS_ENABLED)
    if (!tls_endpoints.empty()) throw std::runtime_error("this build has no TLS adapter");
#endif
#ifndef NEURA_SERVER_HTTP2_ENABLED
    if (options.h2c) throw std::runtime_error("--h2c: this server build has no HTTP/2");
#endif
    if (!options.web_bundle && (options.web_digest || options.web_dev || options.web_render))
        throw std::runtime_error("--web-digest, --web-dev and --web-render require --web-bundle");
    if (options.worker_requests > 1 && options.ready_workers == 0)
        throw std::runtime_error("--worker-requests above one needs a nonzero --ready-workers");
    if (options.service_mode == HostOptions::ServiceMode::Multicore && !options.scheduler_explicit) {
        options.scheduler_mode = neura::nvm::SchedulerMode::Parallel;
    }
    if (options.scheduler_mode == neura::nvm::SchedulerMode::Parallel && options.worker_jit &&
        *options.worker_jit != "off")
        throw std::runtime_error("--worker-jit=on or auto requires --scheduler=reference");
    if (options.snapshot_init == HostOptions::SnapshotInitMode::Off &&
        options.isolation == HostOptions::IsolationMode::Process) {
        if (options.explicit_start && options.zygote)
            throw std::runtime_error("--snapshot-init=off conflicts with --worker-start=zygote");
        options.zygote = false;
    }
    if (options.executors > 0 && options.isolation != HostOptions::IsolationMode::InProcess)
        throw std::runtime_error("--in-process-executors requires --isolation=in-process");
    if (options.scheduler_workers > 0 &&
        options.scheduler_mode == neura::nvm::SchedulerMode::Reference) {
        throw std::runtime_error("--scheduler-workers requires --scheduler=auto or --scheduler=parallel");
    }
    if (options.endpoints.empty() && !options.migrate_only) {
        throw std::runtime_error("at least one --listen or --tls-listen is required");
    }
    if (!tls_endpoints.empty()) {
        if (!options.certificate || !options.key) throw std::runtime_error("--tls-listen needs --cert and --key");
        for (const auto index : tls_endpoints) {
            options.endpoints[index].tls = http::TlsFiles{fs::absolute(*options.certificate), fs::absolute(*options.key)};
        }
    } else if (options.certificate || options.key) {
        throw std::runtime_error("--cert and --key are used only with --tls-listen");
    }
    for (const auto& file : config_files) read_config_file(file, options);
    if (!config_files.empty()) options.config_base = fs::absolute(config_files.back()).parent_path();
    for (const auto& text : config_values) {
        const auto equals = text.find('=');
        if (equals == std::string::npos || equals == 0) throw std::runtime_error("--config expects key=value");
        options.config[text.substr(0, equals)] = text.substr(equals + 1);
    }
    return options;
}

// ---------------------------------------------------------------------------
// Workers

fs::path host_executable(const char* argv0) {
#ifdef __linux__
    std::error_code error;
    auto path = fs::read_symlink("/proc/self/exe", error);
    if (!error) return path;
#elif defined(__APPLE__)
    std::uint32_t size = 0;
    _NSGetExecutablePath(nullptr, &size);
    std::string buffer(size, '\0');
    if (_NSGetExecutablePath(buffer.data(), &size) == 0) return fs::canonical(buffer.c_str());
#elif defined(_WIN32)
    // The module's own path (GetModuleFileNameW): argv[0] may lack the
    // directory and the .exe that CreateProcessW needs.
    std::error_code error;
    auto path = neura::platform::executable_path(error);
    if (!error && !path.empty()) return path;
#endif
    return fs::absolute(argv0);
}

// A path in a worker's command line.
std::string argument_path(const fs::path& path) {
#ifdef _WIN32
    return neura::platform::native_utf8_path(path);
#else
    return path.string();
#endif
}

#ifdef _WIN32
// A worker's process: its identifier, and its handle, which the host's set
// of live workers owns and closes only once the worker has been reaped.
struct Worker {
    worker_pid pid = 0;
    HANDLE handle = nullptr;
    std::unique_ptr<Channel> channel;
    std::size_t requests = 0;
};
#else
// An owned file descriptor, or -1.
class Descriptor {
public:
    Descriptor() = default;
    explicit Descriptor(int descriptor) : descriptor_(descriptor) {}
    Descriptor(Descriptor&& other) noexcept : descriptor_(std::exchange(other.descriptor_, -1)) {}
    Descriptor& operator=(Descriptor&& other) noexcept {
        std::swap(descriptor_, other.descriptor_);
        return *this;
    }
    ~Descriptor() {
        if (descriptor_ >= 0) ::close(descriptor_);
    }
    int get() const { return descriptor_; }

private:
    int descriptor_ = -1;
};

struct Worker {
    pid_t pid = -1;
    std::unique_ptr<Channel> channel;
    std::size_t requests = 0;
    // Readable once the worker exits, or -1 where the system has no such
    // descriptor. The reaper waits on it.
    Descriptor pidfd{};
};
#endif

std::atomic<bool> draining{false};

// A request body whose first piece has been read before the request took
// an S-1 slot; read() returns that piece first, then the rest.
class PrefetchedBody final : public http::RequestBody {
public:
    explicit PrefetchedBody(http::RequestBody& body) : body_(body) {
        for (;;) {
            first_ = body_.read();
            if (first_.status != Status::Woken) break;
        }
        if (first_.status == Status::Data) {
            saved_.assign(first_.data);
            first_.data = saved_;
        }
    }

    // False when the body ended in a failure before any byte: the request
    // is not served.
    bool ready() const { return first_.status == Status::Data || first_.status == Status::End; }

    Piece read() override {
        if (pending_) {
            pending_ = false;
            return first_;
        }
        return body_.read();
    }

    void wake_on(http::WakeDescriptor descriptor) override { body_.wake_on(descriptor); }

private:
    http::RequestBody& body_;
    Piece first_{Status::Failed};
    std::string saved_;
    bool pending_ = true;
};

std::uint64_t request_id_prefix() {
    std::random_device device;
    return (static_cast<std::uint64_t>(device()) << 32) | device();
}

std::string format_request_id(std::uint64_t prefix, std::uint64_t number) {
    static constexpr char hex[] = "0123456789abcdef";
    if (number <= 0xffffffffULL) {
        std::string out(25, '0');
        for (int i = 15; i >= 0; --i) {
            out[static_cast<std::size_t>(i)] = hex[prefix & 0xfU];
            prefix >>= 4;
        }
        out[16] = '-';
        for (int i = 24; i >= 17; --i) {
            out[static_cast<std::size_t>(i)] = hex[number & 0xfU];
            number >>= 4;
        }
        return out;
    }
    char text[40];
    std::snprintf(text, sizeof text, "%016llx-%08llx", static_cast<unsigned long long>(prefix),
                  static_cast<unsigned long long>(number));
    return text;
}

class Host final : public http::Admission {
public:
    Host(HostOptions options, fs::path executable, SqlHost& sql, std::optional<WebBundle> web)
        : options_(std::move(options)), executable_(std::move(executable)), sql_(sql), web_(std::move(web)),
          config_(std::move(options_.config)), sessions_(config_, options_.config_base) {
        const auto bytes = neura::runner::read_file(options_.image);
        neura::util::Sha256 digest;
        digest.update(std::span<const std::uint8_t>(bytes));
        image_digest_ = digest.finish();
        id_prefix_ = request_id_prefix();
        client_workers_ = options_.client_workers.value_or((options_.max_workers + 1) / 2);
        if (options_.isolation == HostOptions::IsolationMode::InProcess) {
            try {
                inproc_image_ = std::make_shared<neura::nvr::Image>(neura::nvr::load(bytes));
            } catch (const neura::nvr::LoadError& error) {
                throw std::runtime_error(std::string("the image does not load: ") + error.what());
            }
            inproc_image_bytes_ = bytes.size();
            select_scheduler(*inproc_image_);
            if (options_.scheduler_mode == neura::nvm::SchedulerMode::Parallel) {
                neura::nvm::ParallelSchedulerConfig config;
                config.workers = options_.scheduler_workers;
                scheduler_metrics_ = std::make_shared<neura::nvm::SchedulerMetrics>(neura::nvm::resolve_worker_count(config));
            }
            if (options_.snapshot_init != HostOptions::SnapshotInitMode::Off) {
                neura::nvm::TierOptions tier_options;
                tier_options.record_statistics = false;
                inproc_tier_cache_ = std::make_shared<neura::nvm::TierCache>(*inproc_image_, tier_options);
                snapshot_init_active_ = true;
            }
#ifdef __linux__
            if (options_.capabilities.net && inproc_image_->transferable_layouts &&
                std::ranges::any_of(inproc_image_->imports, [](const auto& import) {
                    return import.name == "neura.net.resolve" || import.name == "neura.net.connect";
                })) {
                inproc_dns_pool_ = std::make_shared<neura::nvm::BlockingPool>(4, 256);
            }
#endif
            if (options_.capabilities.fs) {
                inproc_fs_pool_ = std::make_shared<neura::nvm::BlockingPool>(4, 256);
            }
            return;
        }
        nvr_check(bytes);
        if (options_.snapshot_init == HostOptions::SnapshotInitMode::Require && !options_.zygote) {
            throw std::runtime_error("--snapshot-init=require needs a zygote or --isolation=in-process");
        }
        if (options_.snapshot_init != HostOptions::SnapshotInitMode::Off && options_.zygote) {
            snapshot_init_active_ = true;
        }
        if (const char* text = std::getenv("NEURA_SERVER_TEST_REFUSE_ASSIGN")) {
            refusals_left_ = std::strtol(text, nullptr, 10);
        }
        worker_arguments_ = worker_arguments();
        worker_environment_ = worker_environment();
#ifndef _WIN32
        for (const auto& [name, value] : worker_environment_) worker_environ_text_.push_back(name + "=" + value);
        for (auto& entry : worker_environ_text_) worker_environ_.push_back(entry.data());
        worker_environ_.push_back(nullptr);
#endif
#ifdef _WIN32
        job_ = create_worker_job();
        // WSAPoll waits on sockets only, so the reaper's wake-up is a socket
        // pair, not a pipe.
        std::error_code error;
        const auto pair = neura::platform::socket_pair(error);
        if (error) {
            throw std::runtime_error("cannot create the reaper's wake sockets: " + neura::platform::error_message(error));
        }
        wake_[0] = pair[0];
        wake_[1] = pair[1];
        for (const auto end : wake_) (void)neura::platform::set_nonblocking(end);
#else
        if (options_.zygote) start_zygote();
        if (::pipe(wake_) != 0) throw std::runtime_error("cannot create the reaper's wake pipe");
        for (const int end : wake_) {
            ::fcntl(end, F_SETFD, FD_CLOEXEC);
            ::fcntl(end, F_SETFL, ::fcntl(end, F_GETFL) | O_NONBLOCK);
        }
#endif
#ifdef __linux__
        reap_epoll_ = ::epoll_create1(EPOLL_CLOEXEC);
        epoll_event wake{};
        wake.events = EPOLLIN;
        wake.data.fd = wake_[0];
        if (reap_epoll_ < 0 || ::epoll_ctl(reap_epoll_, EPOLL_CTL_ADD, wake_[0], &wake) != 0) {
            throw std::runtime_error("cannot create the reaper's event set");
        }
#endif
        reaper_ = std::jthread([this](std::stop_token stop) { reap(stop); });
        if (options_.ready_workers > 0) spawner_ = std::jthread([this](std::stop_token stop) { keep_ready(stop); });
    }

    ~Host() {
        {
            // With the lock: the spawner has either not looked for the stop
            // yet or already waits, so it cannot miss the notification.
            std::lock_guard lock(ready_mutex_);
            spawner_.request_stop();
        }
        ready_changed_.notify_all();
        if (spawner_.joinable()) spawner_.join();
        {
            std::lock_guard lock(ready_mutex_);
            ready_.clear(); // Closing the channels ends the ready workers.
        }
        reaper_.request_stop();
        if (reaper_.joinable()) {
            wake_reaper();
            reaper_.join();
        }
        runner_slots_.clear();
        inproc_fs_pool_.reset();
        inproc_dns_pool_.reset();
#ifdef _WIN32
        // Closing the job ends the workers that remain (the ready ones the
        // reaper never had); the wake sockets go after the reaper.
        {
            std::lock_guard lock(pids_mutex_);
            live_.clear();
        }
        if (job_ != nullptr) ::CloseHandle(job_);
        for (const auto end : wake_) {
            if (end != neura::platform::invalid_socket) (void)neura::platform::close_socket(end);
        }
#else
        std::lock_guard lock(zygote_mutex_);
        zygote_.reset();
#endif
    }

    // The startup check (Backend030): one worker runs `serve`, which answers
    // the check without calling a route. True when it answered below 400
    // and exited with status 0.
    bool check_startup() {
        neura::nvm::ServerRequest request;
        request.kind = neura::nvm::ServerRequest::startup_check;
        request.request_id = next_id();
        request.method = "GET";
        request.target = "/";
        request.scheme = "http";
        request.peer = "127.0.0.1";
        const auto timeout = std::chrono::duration_cast<std::chrono::nanoseconds>(options_.limits.http.request_timeout);
        request.deadline = std::chrono::duration_cast<std::chrono::nanoseconds>(
                               std::chrono::system_clock::now().time_since_epoch()).count() + timeout.count();
        RecordingWriter writer;
        if (options_.isolation == HostOptions::IsolationMode::InProcess) {
            std::atomic<bool> cancelled{false};
            int run_status = 0;
            const auto outcome = serve_in_process(
                request, nullptr, writer, Clock::now() + options_.limits.http.request_timeout, {}, cancelled, &run_status);
            if (!outcome.done || writer.status >= 400 || run_status != 0) {
                log(4, request.request_id, "startup check failed",
                    {{"status", std::to_string(writer.status)}, {"exit_status", std::to_string(run_status)}});
                return false;
            }
            ready_for_requests_ = true;
            return true;
        }
        auto worker = spawn();
        if (!worker) return false;
        const auto outcome = exchange(*worker, request, nullptr, writer, Clock::now() + options_.limits.http.request_timeout);
#ifdef _WIN32
        worker->channel.reset();
        const std::chrono::milliseconds grace = options_.grace;
        if (::WaitForSingleObject(worker->handle, static_cast<DWORD>(grace.count())) == WAIT_TIMEOUT) kill_worker(worker->pid);
        const auto status = reap_now(*worker);
        const bool exited = status.success();
#else
        worker->channel.reset();
        const int status = await_exit(*worker);
        const bool exited = WIFEXITED(status) && WEXITSTATUS(status) == 0;
#endif
        if (!outcome.done || writer.status >= 400 || !exited) {
            log(4, request.request_id, "startup check failed",
                {{"status", std::to_string(writer.status)}, {"worker_exit", describe_exit(status)}});
            return false;
        }
        ready_for_requests_ = true;
        return true;
    }

    // The responder of one connection, called at the end of a request's
    // head. The worker is assigned at once and the body streams to it; S-8
    // runs from the end of the head. The response streams back to the client
    // as the worker produces it, after the request body has been received.
    void handle(const http::RequestHead& head, http::RequestBody& body, http::ResponseWriter& writer,
                http::ConnectionClock::time_point head_deadline, const std::string& peer, bool secure) {
        // Paired with response_written(), which the connection calls once
        // this response has been written or has failed.
        ++shared_.in_flight;
        handle_received(head, body, writer, head_deadline, peer, secure, Verdict::Handler);
    }

    // handle() for a request counted by received(), which admit() may have
    // decided on.
    void handle_received(const http::RequestHead& head, http::RequestBody& body, http::ResponseWriter& writer,
                         http::ConnectionClock::time_point head_deadline, const std::string& peer, bool secure,
                         Verdict verdict) {
        // The S-1 slot is held until the request's worker has been reaped
        // or returned to the bounded S-2 queue after teardown.
        bool slot_held = verdict == Verdict::Admitted;
        struct Release {
            Host& host;
            bool& held;
            const std::string& peer;
            ~Release() {
                if (held) host.release(peer);
            }
        } release{*this, slot_held, peer};
        const auto deadline = head_deadline - http::host_deadline_margin;
        // A request with a body takes no S-1 slot until its first body byte
        // has arrived (S-15 bounds that wait): a client that sends heads and
        // then nothing holds connections, not workers. A body that ends
        // here is answered by the connection (408, 413, 504, or a close).
        std::optional<PrefetchedBody> prefetched;
        if (head.framing == http::BodyFraming::Chunked ||
            (head.framing == http::BodyFraming::ContentLength && head.content_length > 0)) {
            prefetched.emplace(body);
            if (!prefetched->ready()) return;
        }
        http::RequestBody& request_body = prefetched ? static_cast<http::RequestBody&>(*prefetched) : body;
        if (!serves_host(head)) {
            count_response(421);
            write_buffered(writer, misdirected());
            return;
        }
        if (verdict == Verdict::Handler) slot_held = admit(deadline, peer);
        // A slot granted too late, in admit() or while the request was queued, serves nothing.
        if (!slot_held || (verdict == Verdict::Admitted && Clock::now() >= deadline)) {
            count_response(503);
            ++metrics_.rejected;
            write_buffered(writer, unavailable());
            return;
        }

        const auto route = web_ ? web_->route(head) : WebRoute{};
        if (route.kind == WebRoute::Kind::File || route.kind == WebRoute::Kind::Development) {
            // Reads files, and may wait for a render worker.
            neura::platform::before_blocking();
            count_response(web_->respond(writer, route, options_.limits.http.response_bytes, image_digest_));
            return;
        }
        // The request's texts stay in the head, which its connection leaves as
        // it is until this call returns: the next head is read, and one of
        // HTTP/2 dropped, only afterwards, and trailers never enter it.
        const auto request_id = next_id();
        neura::nvm::ServerRequestView request;
        request.request_id = request_id;
        request.method = head.method;
        request.target = head.target;
        request.headers = {&head.headers, head.headers.size(), [](const void* from, std::size_t i) {
            const auto& header = (*static_cast<const std::vector<http::Header>*>(from))[i];
            return neura::nvm::HeaderViews::Field(header.name, header.value);
        }};
        // The length an HTTP/2 head declares is not the body's while the
        // stream is open: only reading to its end finds that it ended well.
        request.body_length = head.stream_open                                 ? -1
                              : head.framing == http::BodyFraming::ContentLength ? static_cast<std::int64_t>(head.content_length)
                              : head.framing == http::BodyFraming::Chunked     ? -1
                                                                               : 0;
        request.peer = peer;
        request.scheme = secure ? "https" : "http";
        const auto left = std::chrono::duration_cast<std::chrono::nanoseconds>(deadline - Clock::now());
        request.deadline = std::chrono::duration_cast<std::chrono::nanoseconds>(
                               std::chrono::system_clock::now().time_since_epoch()).count() + left.count();

        // A worker that provably ran nothing (its channel refused the
        // Assign) is replaced once; no request is run twice. The refused
        // worker is killed and reaped before its replacement starts, so the
        // slot never stands for two processes.
        if (options_.isolation == HostOptions::IsolationMode::InProcess) {
            std::atomic<bool> cancelled{false};
            const bool track_cancel = writer.supports_cancel();
            if (track_cancel) writer.on_cancel([&cancelled] { cancelled.store(true, std::memory_order_release); });
            const auto outcome = serve_in_process(request, &request_body, writer, deadline, route, cancelled);
            if (track_cancel) writer.on_cancel({});
            finish_handle_outcome(request, outcome, cancelled.load(std::memory_order_acquire), writer);
            return;
        }
        Outcome outcome;
        std::optional<Worker> worker;
        // An HTTP/2 client that resets the stream cancels the request: the
        // writer calls this, and the worker is killed at once.
        std::atomic<bool> cancelled{false};
        for (int attempt = 0; attempt < 2; ++attempt) {
            worker = attempt == 0 ? take_worker() : spawn();
            if (!worker) break;
#ifdef _WIN32
            writer.on_cancel([this, pid = worker->pid, &cancelled] {
                cancelled = true;
                kill_worker(pid);
            });
#else
            writer.on_cancel([pid = worker->pid, &cancelled] {
                cancelled = true;
                ::kill(pid, SIGKILL);
            });
#endif
            outcome = exchange(*worker, request, &request_body, writer, deadline, route);
            writer.on_cancel({});
            // A request the client cancelled is not given a new worker.
            if (!outcome.unassigned || cancelled.load()) break;
            log(attempt == 0 ? 3 : 4, request.request_id,
                attempt == 0 ? "a worker refused its assignment; using a new one"
                             : "the new worker refused its assignment too");
            if (attempt == 0) ++metrics_.retried;
            discard(*worker);
            worker.reset();
        }
        if (!worker) {
            log(4, request.request_id, "could not start a request worker");
            count_response(500);
            if (!writer.started()) write_buffered(writer, error_response(500));
            return;
        }
        const worker_pid pid = worker->pid;
        // exchange() has destroyed the SQL session and returned its leases.
        // A successful reply alone is insufficient: wait for confirmation
        // that the worker has destroyed this assignment's VM and services.
        if (outcome.done && !cancelled.load() && ++worker->requests < options_.worker_requests &&
            recycle(*worker, deadline)) {
            count_response(static_cast<int>(outcome.status));
            return;
        }
        // A worker past its deadline, one that broke the protocol, one whose
        // client or request body failed, is killed; one that closed its
        // channel is left its grace period to exit.
        if (outcome.timed_out || outcome.body_failed || outcome.client_failed || outcome.too_large ||
            worker->channel->status() == Channel::Status::Failed ||
            worker->channel->status() == Channel::Status::TimedOut) {
#ifdef _WIN32
            kill_worker(pid);
#else
            ::kill(pid, SIGKILL);
#endif
        }
        worker->channel.reset();
#ifdef _WIN32
        hand_to_reaper(pid, request_id, outcome.done, peer);
#else
        hand_to_reaper(pid, std::move(worker->pidfd), request_id, outcome.done, peer);
#endif
        slot_held = false;
        finish_handle_outcome(request, outcome, cancelled.load(), writer);
    }

    // GET /livez, /readyz and /metrics on the admin listener.
    http::BufferedResponse admin(const http::RequestHead& head) {
        http::BufferedResponse response;
        response.headers.push_back({"Content-Type", "text/plain; charset=utf-8"});
        response.headers.push_back({"Cache-Control", "no-store"});
        const auto path = std::string_view(head.target).substr(0, head.target.find('?'));
        if (head.method != "GET" && head.method != "HEAD") {
            response.status = 405;
            response.headers.push_back({"Allow", "GET, HEAD"});
            return response;
        }
        if (path == "/livez") {
            response.body = "ok\n";
        } else if (path == "/readyz") {
            const bool ready = ready_for_requests_.load() && !draining.load();
            response.status = ready ? 200 : 503;
            response.body = ready ? "ready\n" : (draining.load() ? "draining\n" : "starting\n");
        } else if (path == "/metrics") {
            response.headers[0].value = "text/plain; version=0.0.4; charset=utf-8";
            response.body = metrics_text();
        } else {
            response.status = 404;
            response.body = "not found\n";
        }
        return response;
    }

    void mark_ready() { ready_for_requests_ = true; }

    // NEURA_TIER_EXITS=1: the process ends without destroying the cache of
    // the in-process requests, which would write them.
    void write_native_exits() const {
        if (!inproc_tier_cache_ || !neura::nvm::tier_exits_enabled()) return;
        std::cerr << neura::nvm::describe_native_exits(inproc_tier_cache_->statistics().native_exits, 20);
    }

    // Serialize the drain boundary with both paths to S-1. A waiter must
    // not need a running worker to exit before it can send its 503.
    void begin_drain() {
        std::lock_guard lock(admission_mutex_);
        draining.store(true, std::memory_order_seq_cst);
        for (auto place = slot_waiters_.begin(); place != slot_waiters_.end();) {
            const auto here = place++;
            if (auto* request = (*here)->request) {
                end_wait(here);
                request->decided(Verdict::Refused);
            } else {
                (*here)->wake.notify_one();
            }
        }
    }

    // http::Admission, for the event loops: the same limits, with a waiter in
    // the same S-3 queue that is told of its slot instead of a thread woken.
    void received() override { ++shared_.in_flight; }

    std::optional<Verdict> admit(const http::RequestHead& head, const std::string& peer, Waiter& request) override {
        if (!serves_host(head)) return Verdict::Handler; // Answered 421, whatever runs.
        if (admit_at_once(peer)) return Verdict::Admitted;
        auto waiter = std::make_unique<SlotWaiter>(peer);
        waiter->request = &request;
        slow_waiters_.fetch_add(1, std::memory_order_seq_cst);
        std::lock_guard lock(admission_mutex_);
        const auto verdict = admit_locked(peer);
        if (verdict == Verdict::Handler) {
            slot_waiters_.push_back(waiter.release());
            return std::nullopt;
        }
        slow_waiters_.fetch_sub(1, std::memory_order_seq_cst);
        return verdict;
    }

    bool withdraw(Waiter& request) override {
        std::lock_guard lock(admission_mutex_);
        const auto place = std::ranges::find(slot_waiters_, &request, &SlotWaiter::request);
        if (place == slot_waiters_.end()) return false;
        end_wait(place);
        return true;
    }

    void abandon(const std::string& peer, Verdict verdict) override {
        if (verdict == Verdict::Admitted) release(peer);
        --shared_.in_flight;
    }

    void log(std::uint32_t level, std::string_view id, std::string_view message,
             const neura::nvm::HeaderPairs& fields = {}) {
        const auto line = json_log_line(level, id, message, fields);
        std::lock_guard lock(log_mutex_);
        std::cerr << line << std::flush;
    }

#ifdef __linux__
    // Whether requests of the image may wait on their event loop for all their tasks.
    bool runs_tasks_on_loops() const {
        return inproc_image_ && inproc_image_->transferable_layouts && !options_.record_directory &&
               options_.scheduler_mode != neura::nvm::SchedulerMode::Parallel;
    }
    // Called once, before the first connection; the host then answers with
    // the reactor's metrics too.
    void count_reactor(const http::Reactor& reactor) { reactor_.store(&reactor, std::memory_order_release); }
#endif

    std::size_t in_flight() const { return shared_.in_flight.load(); }
    void response_written() { --shared_.in_flight; }

    // S-1 slots in use. A request holds its slot from admission until its
    // worker has been reaped, so this is 0 only when every worker that took
    // a request has exited. Ready workers and the zygote hold none.
    std::size_t slots_held() {
        return shared_.running.load(std::memory_order_acquire);
    }

#ifdef _WIN32
    void kill_all() {
        std::lock_guard lock(pids_mutex_);
        for (auto& [pid, process] : live_) (void)process.terminate(kill_signal);
    }

    // Ends a worker as SIGKILL would: exit code 128 + 9, which its status
    // then describes as signal 9 (W10). A worker already reaped is left
    // alone; its handle is closed.
    void kill_worker(worker_pid pid) {
        std::lock_guard lock(pids_mutex_);
        if (const auto found = live_.find(pid); found != live_.end()) (void)found->second.terminate(kill_signal);
    }
#else
    void kill_all() {
        {
            std::lock_guard lock(pids_mutex_);
            for (const auto pid : live_) ::kill(pid, SIGKILL);
        }
        std::lock_guard lock(zygote_mutex_);
        if (zygote_) ::kill(zygote_->pid(), SIGKILL);
    }
#endif

private:
    struct Outcome {
        bool done = false;
        bool timed_out = false;
        bool too_large = false;
        bool unassigned = false;    // The channel ended before the Assign was taken.
        bool body_failed = false;   // The request body could not be read to its end.
        bool client_failed = false; // The response could not be written to the client.
        std::uint32_t status = 0;
    };

    // The response of a startup check, which goes to no client.
    struct RecordingWriter final : http::ResponseWriter {
        http::StreamStatus start(int code, const std::vector<http::Header>&, std::optional<std::uint64_t>) override {
            status = code;
            begun = true;
            return http::StreamStatus::Ready;
        }
        http::StreamStatus write(std::string_view) override { return http::StreamStatus::Ready; }
        http::StreamStatus finish() override { return http::StreamStatus::Ready; }
        bool started() const override { return begun; }
        int status = 0;
        bool begun = false;
    };

    static void write_buffered(http::ResponseWriter& writer, const http::BufferedResponse& response) {
        if (writer.start(response.status, response.headers, response.body.size()) != http::StreamStatus::Ready) return;
        if (writer.write(response.body) != http::StreamStatus::Ready) return;
        (void)writer.finish();
    }

    void select_scheduler(const neura::nvr::Image& image) {
        if (options_.scheduler_mode != neura::nvm::SchedulerMode::Auto) return;
        neura::nvm::RunLimits limits;
        limits.scheduler_mode = options_.worker_jit && *options_.worker_jit != "off"
            ? neura::nvm::SchedulerMode::Reference : neura::nvm::SchedulerMode::Auto;
        limits.parallel_config.workers = options_.scheduler_workers;
        neura::nvm::resolve_auto_scheduler(image, limits);
        options_.scheduler_mode = limits.scheduler_mode;
        options_.scheduler_workers = limits.scheduler_mode == neura::nvm::SchedulerMode::Parallel
            ? limits.parallel_config.workers : 0;
    }

    void nvr_check(const std::vector<std::uint8_t>& bytes) {
        try {
            select_scheduler(neura::nvr::load(bytes));
        } catch (const neura::nvr::LoadError& error) {
            throw std::runtime_error(std::string("the image does not load: ") + error.what());
        }
    }

#ifdef _WIN32
    // "exited N", "signal N" (a worker the host ended) or "crashed 0x..."
    // (an NTSTATUS), W10.
    static std::string describe_exit(const neura::platform::ExitStatus& status) { return status.describe(); }
#else
    static std::string describe_exit(int status) {
        if (WIFEXITED(status)) return "status " + std::to_string(WEXITSTATUS(status));
        if (WIFSIGNALED(status)) return "signal " + std::to_string(WTERMSIG(status));
        return "unknown";
    }
#endif

    std::string next_id() {
        return format_request_id(id_prefix_, shared_.sequence.fetch_add(1) + 1);
    }

    static http::BufferedResponse error_response(int status) {
        http::BufferedResponse response;
        response.status = status;
        response.headers.push_back({"Content-Type", "application/json"});
        response.body = status == 504 ? R"({"error":"timeout"})" : R"({"error":"internal"})";
        return response;
    }

    static std::string lowercase(std::string text) {
        for (auto& c : text) if (c >= 'A' && c <= 'Z') c = static_cast<char>(c - 'A' + 'a');
        return text;
    }

public:
    // Called once, after the listeners are bound and before the first
    // request: the Host values --local-hosts allows.
    void allow_local_hosts(std::span<const http::BoundEndpoint> endpoints) {
        for (const auto& endpoint : endpoints) {
            const auto port = ":" + std::to_string(endpoint.port);
            for (const char* name : {"127.0.0.1", "localhost", "[::1]"}) local_hosts_.push_back(name + port);
        }
    }

private:
    // With `origin` configured, only a Host it names is served: a page on
    // another name that resolves here (DNS rebinding) reaches nothing.
    // --local-hosts allows only a loopback name with a listener's port.
    bool serves_host(const http::RequestHead& head) const {
        if (sessions_.origins().empty() && local_hosts_.empty()) return true;
        const http::Header* host = nullptr;
        std::size_t hosts = 0;
        for (const auto& header : head.headers) {
            if (header.name != "host") continue;
            host = &header;
            ++hosts;
        }
        return hosts == 1 && sessions_.allowed_host(host->value) &&
               (local_hosts_.empty() || std::ranges::find(local_hosts_, lowercase(host->value)) != local_hosts_.end());
    }

    static http::BufferedResponse misdirected() {
        http::BufferedResponse response;
        response.status = 421;
        response.headers.push_back({"Content-Type", "application/json"});
        response.body = R"({"error":"misdirected"})";
        return response;
    }

    static http::BufferedResponse unavailable() {
        http::BufferedResponse response;
        response.status = 503;
        response.headers.push_back({"Retry-After", "1"});
        response.headers.push_back({"Content-Type", "application/json"});
        response.body = R"({"error":"unavailable"})";
        return response;
    }

    // S-1 running and S-3 waiting, with at most S-16 of the S-1 slots held
    // by one client address. A request from an address at S-16 waits in S-3
    // as one that finds S-1 full does, so one client cannot take every slot:
    // others are served while its requests wait or time out.
    // Whether `peer` could take a slot now. Called with admission_mutex_ held.
    bool try_acquire_running() noexcept {
        auto cur = shared_.running.load(std::memory_order_acquire);
        while (cur < options_.max_workers) {
            if (shared_.running.compare_exchange_weak(cur, cur + 1, std::memory_order_seq_cst, std::memory_order_acquire))
                return true;
        }
        return false;
    }

    bool slot_fits(const std::string& peer) const {
        if (shared_.running.load(std::memory_order_seq_cst) >= options_.max_workers) return false;
        if (client_workers_ >= options_.max_workers) return true;
        const auto found = held_by_client_.find(peer);
        return found == held_by_client_.end() || found->second < client_workers_;
    }

    // Without the lock: when no client can reach S-16 before S-1 is full and
    // nobody waits.
    bool admit_at_once(const std::string& peer) {
        if (client_workers_ >= options_.max_workers && !draining.load(std::memory_order_acquire) &&
            slow_waiters_.load(std::memory_order_acquire) == 0) {
            if (try_acquire_running()) {
                if (!draining.load(std::memory_order_seq_cst) &&
                    slow_waiters_.load(std::memory_order_seq_cst) == 0) {
                    return true;
                }
                release(peer);
            }
        }
        return false;
    }

    // A slot, a refusal, or neither: then the request is counted in S-3 and
    // the caller puts it into slot_waiters_. Called with admission_mutex_
    // held and slow_waiters_ raised.
    Verdict admit_locked(const std::string& peer) {
        if (draining.load(std::memory_order_acquire)) return Verdict::Refused;
        if (slot_fits(peer) && try_acquire_running()) {
            if (client_workers_ < options_.max_workers) ++held_by_client_[peer];
            return Verdict::Admitted;
        }
        if (waiting_.load(std::memory_order_relaxed) >= options_.max_queue) return Verdict::Refused;
        waiting_.fetch_add(1, std::memory_order_relaxed);
        return Verdict::Handler;
    }

    bool admit(Clock::time_point deadline, const std::string& peer) {
        if (Clock::now() >= deadline) return false;
        if (admit_at_once(peer)) return true;
        slow_waiters_.fetch_add(1, std::memory_order_seq_cst);
        struct SlowGuard {
            std::atomic<std::size_t>& count;
            ~SlowGuard() { count.fetch_sub(1, std::memory_order_seq_cst); }
        } slow_guard{slow_waiters_};
        std::unique_lock lock(admission_mutex_);
        if (const auto verdict = admit_locked(peer); verdict != Verdict::Handler) return verdict == Verdict::Admitted;
        SlotWaiter self(peer);
        const auto place = slot_waiters_.insert(slot_waiters_.end(), &self);
        if (neura::platform::current_blocking_hook() != nullptr) {
            // In the queue, so the slot can be granted meanwhile.
            lock.unlock();
            neura::platform::before_blocking();
            lock.lock();
        }
        for (;;) {
            if (self.granted || draining.load(std::memory_order_acquire)) break;
            if (self.wake.wait_until(lock, deadline) == std::cv_status::timeout) break;
        }
        slot_waiters_.erase(place);
        waiting_.fetch_sub(1, std::memory_order_relaxed);
        if (self.granted) {
            if (draining.load(std::memory_order_acquire) || Clock::now() >= deadline) {
                release_locked(peer);
                return false;
            }
            return true;
        }
        return false;
    }

    // A request waiting for an S-1 slot, in slot_waiters_ while it waits.
    struct SlotWaiter {
        explicit SlotWaiter(const std::string& waiting) : peer(waiting) {}
        const std::string& peer;
        std::condition_variable wake;
        bool granted = false; // Direct FIFO slot handoff from release_locked().
        Waiter* request = nullptr; // Of an event loop, which is told instead of woken; the list owns this then.
    };

    // Ends the wait of a request of the event loops: it leaves S-3. Called
    // with admission_mutex_ held.
    void end_wait(std::list<SlotWaiter*>::iterator place) {
        delete *place;
        slot_waiters_.erase(place);
        waiting_.fetch_sub(1, std::memory_order_relaxed);
        slow_waiters_.fetch_sub(1, std::memory_order_seq_cst);
    }

    // Gives a waiter the slot taken for it. Called with admission_mutex_ held.
    void grant(std::list<SlotWaiter*>::iterator place) {
        auto& waiter = **place;
        if (auto* request = waiter.request) {
            end_wait(place);
            request->decided(Verdict::Admitted);
        } else {
            waiter.granted = true;
            waiter.wake.notify_one();
        }
    }

    // Transfers the freed slot directly to the first eligible waiter in FIFO
    // arrival order so keep-alive connections cannot starve waiting peers.
    // Called with admission_mutex_ held.
    void release_locked(const std::string& peer) {
        const bool track_per_client = client_workers_ < options_.max_workers;
        if (track_per_client) {
            if (const auto found = held_by_client_.find(peer); found != held_by_client_.end() && found->second > 0) {
                --found->second;
                if (found->second == 0 && held_by_client_.size() > 256) held_by_client_.erase(found);
            }
        }
        if (!draining.load(std::memory_order_acquire)) {
            for (auto place = slot_waiters_.begin(); place != slot_waiters_.end(); ++place) {
                if ((*place)->granted) continue;
                if (track_per_client) {
                    auto& count = held_by_client_[(*place)->peer];
                    if (count >= client_workers_) continue;
                    ++count;
                }
                grant(place);
                return;
            }
        }
        shared_.running.fetch_sub(1, std::memory_order_seq_cst);
    }

    void release(const std::string& peer) {
        if (client_workers_ >= options_.max_workers) {
            shared_.running.fetch_sub(1, std::memory_order_seq_cst);
            if (slow_waiters_.load(std::memory_order_seq_cst) == 0) return;
            std::lock_guard lock(admission_mutex_);
            if (!draining.load(std::memory_order_acquire)) {
                for (auto place = slot_waiters_.begin(); place != slot_waiters_.end(); ++place) {
                    if ((*place)->granted) continue;
                    if (!try_acquire_running()) return;
                    grant(place);
                    return;
                }
            }
            return;
        }
        std::lock_guard lock(admission_mutex_);
        release_locked(peer);
    }

    // The worker's options after --worker or --zygote, without the image.
    std::vector<std::string> worker_arguments() const {
        std::vector<std::string> arguments;
        const auto& caps = options_.capabilities;
        if (caps.fs) {
            std::string option = "--allow-fs";
            for (std::size_t i = 0; i < caps.fs_prefixes.size(); ++i) {
                option += (i == 0 ? "=" : ",") + caps.fs_prefixes[i];
            }
            arguments.push_back(option);
        }
        if (caps.net) arguments.emplace_back("--allow-net");
        if (caps.http_client) {
            arguments.push_back(neura::cli::http_client_option(
                caps.http_client_origins ? &*caps.http_client_origins : nullptr));
        }
        if (caps.env) arguments.emplace_back("--allow-env");
        if (caps.sql) arguments.emplace_back("--allow-sql");
        if (options_.record_directory) arguments.push_back("--record-dir=" + argument_path(*options_.record_directory));
        arguments.push_back("--max-response-bytes=" + std::to_string(options_.limits.http.response_bytes));
        if (options_.scheduler_explicit || options_.scheduler_mode == neura::nvm::SchedulerMode::Parallel) {
            arguments.push_back(std::string("--scheduler=") +
                                (options_.scheduler_mode == neura::nvm::SchedulerMode::Parallel ? "parallel"
                                                                                                : "reference"));
        }
        if (options_.scheduler_workers > 0) {
            arguments.push_back("--scheduler-workers=" + std::to_string(options_.scheduler_workers));
        }
        if (options_.max_steps) arguments.push_back("--max-steps=" + std::to_string(*options_.max_steps));
        if (options_.worker_tier) arguments.push_back("--tier=" + std::to_string(*options_.worker_tier));
        if (options_.worker_jit) arguments.push_back("--jit=" + *options_.worker_jit);
        if (options_.holds_secrets) arguments.emplace_back("--no-core");
        if (options_.worker_requests > 1) arguments.emplace_back("--reuse");
        arguments.push_back(argument_path(options_.image));
        return arguments;
    }

    // A variable that holds one of the host's secrets.
    bool secret_variable(std::string_view name) const {
#ifdef _WIN32
        // Windows names match without case.
        std::string upper(name);
        for (auto& c : upper) c = static_cast<char>(c >= 'a' && c <= 'z' ? c - 'a' + 'A' : c);
        for (const auto& secret : options_.secret_env) {
            std::string other(secret);
            for (auto& c : other) c = static_cast<char>(c >= 'a' && c <= 'z' ? c - 'a' + 'A' : c);
            if (other == upper) return true;
        }
        return options_.postgres && upper.starts_with("PG");
#else
        return options_.secret_env.contains(name) || (options_.postgres && name.starts_with("PG"));
#endif
    }

    // The environment of the workers and of the zygote. With --allow-env,
    // the host's, without the variables of its secrets. Without it, a
    // program cannot read the environment, and a worker gets only what the
    // runtime and its libraries read (listed below), again without secrets: nothing else is there to be read
    // through /proc/self/environ either. Windows keeps the host's variables
    // but the secrets, since a process there needs system variables
    // (SystemRoot among them) that differ between versions.
    std::vector<std::pair<std::string, std::string>> worker_environment() const {
        std::vector<std::pair<std::string, std::string>> variables;
        for (auto& [name, value] : neura::platform::environment()) {
            if (secret_variable(name)) continue;
#ifndef _WIN32
            // What the runtime and its libraries read: the dynamic loader,
            // OpenSSL's trust store (for --allow-http-client), and the
            // sanitizer and coverage settings of instrumented builds.
            static constexpr std::string_view kept[] = {
                "PATH", "HOME", "TMPDIR", "TZ", "LANG", "LD_LIBRARY_PATH", "DYLD_LIBRARY_PATH", "SSL_CERT_FILE",
                "SSL_CERT_DIR", "ASAN_OPTIONS", "UBSAN_OPTIONS", "LSAN_OPTIONS", "TSAN_OPTIONS", "MSAN_OPTIONS",
                "LLVM_PROFILE_FILE"};
            const bool runtime = name.starts_with("NEURA_") || name.starts_with("LC_") ||
                                 std::ranges::find(kept, std::string_view(name)) != std::end(kept);
            if (!options_.capabilities.env && !runtime) continue;
#endif
            variables.emplace_back(std::move(name), std::move(value));
        }
        return variables;
    }

    // The test hook NEURA_SERVER_TEST_REFUSE_ASSIGN=N: the first N workers
    // started refuse their Assign (WorkerOptions::refuse_assign).
    bool take_refusal() {
        auto left = refusals_left_.load();
        while (left > 0 && !refusals_left_.compare_exchange_weak(left, left - 1)) {}
        return left > 0;
    }

#ifdef _WIN32
    // The job of every worker (W27): it ends them when its last handle
    // closes, with the host however the host ends, and ends a worker that
    // raises an unhandled exception without an error report dialog.
    static HANDLE create_worker_job() {
        const HANDLE job = ::CreateJobObjectW(nullptr, nullptr);
        if (job == nullptr) {
            throw std::runtime_error("cannot create the job of the request workers: " +
                                     neura::platform::error_message(neura::platform::last_error()));
        }
        JOBOBJECT_EXTENDED_LIMIT_INFORMATION limits{};
        limits.BasicLimitInformation.LimitFlags =
            JOB_OBJECT_LIMIT_KILL_ON_JOB_CLOSE | JOB_OBJECT_LIMIT_DIE_ON_UNHANDLED_EXCEPTION;
        if (!::SetInformationJobObject(job, JobObjectExtendedLimitInformation, &limits, sizeof limits)) {
            const auto code = neura::platform::last_error();
            ::CloseHandle(job);
            throw std::runtime_error("cannot configure the job of the request workers: " +
                                     neura::platform::error_message(code));
        }
        return job;
    }

    // Starts `neura-server-host --worker --channel=<socket>` with `channel`
    // (the worker's end) inherited through the handle list and nothing else
    // but the standard streams. The image's console output goes to the
    // host's standard error, as on POSIX. In a new process group, so a Ctrl+C
    // or Ctrl+Break the host is sent is not sent to its workers; they ignore
    // the console's own events too (read_worker_options). The worker joins
    // the job before it is used: one that cannot is ended and not used.
    std::optional<neura::platform::Process> exec_worker(neura::platform::native_socket channel, bool refuse) {
        namespace platform = neura::platform;
        std::vector<std::string> arguments{argument_path(executable_), "--worker",
                                           "--channel=" + std::to_string(channel)};
        if (refuse) arguments.emplace_back("--test-refuse-assign");
        arguments.insert(arguments.end(), worker_arguments_.begin(), worker_arguments_.end());
        platform::Spawn spawn;
        spawn.program = executable_;
        spawn.arguments = std::move(arguments);
        const HANDLE error_stream = ::GetStdHandle(STD_ERROR_HANDLE);
        spawn.output = error_stream == nullptr || error_stream == INVALID_HANDLE_VALUE ? platform::Stdio::null()
                                                                                       : platform::Stdio::from(error_stream);
        spawn.inherit.push_back(reinterpret_cast<platform::native_file>(channel));
        spawn.environment = worker_environment_;
        spawn.new_process_group = true;
        std::error_code error;
        auto process = platform::Process::start(spawn, error);
        if (!process) {
            // The reason is logged once; each request that then gets no
            // worker is answered 500 and logged by handle().
            if (!start_failure_logged_.exchange(true)) {
                log(4, {}, "cannot start a request worker", {{"reason", platform::error_message(error)}});
            }
            return std::nullopt;
        }
        if (!::AssignProcessToJobObject(job_, process.native_handle())) {
            const auto code = platform::last_error();
            (void)process.terminate(kill_signal);
            (void)process.wait();
            log(4, {}, "cannot place a request worker in the host's job; it was ended",
                {{"reason", platform::error_message(code)}});
            return std::nullopt;
        }
        return process;
    }

    std::optional<Worker> spawn() {
        namespace platform = neura::platform;
        std::error_code error;
        const auto pair = platform::socket_pair(error);
        if (error) return std::nullopt;
        const bool refuse = take_refusal();
        auto process = exec_worker(pair[1], refuse);
        (void)platform::close_socket(pair[1]);
        if (!process) {
            (void)platform::close_socket(pair[0]);
            return std::nullopt;
        }
        Worker worker{process->pid(), process->native_handle(), nullptr};
        {
            std::lock_guard lock(pids_mutex_);
            live_.emplace(worker.pid, std::move(*process));
        }
        metrics_.often.add(Metrics::starts);
        worker.channel = std::make_unique<Channel>(pair[0], worker::PeerRole::Host, worker::server_identity(image_digest_));
        worker::Hello hello;
        hello.role = worker::PeerRole::Host;
        hello.identity = worker::server_identity(image_digest_);
        if (worker.channel->greet(hello, Clock::now() + 10s) != Channel::Status::Ok) {
            log(4, {}, "request worker failed its greeting");
            discard(worker);
            return std::nullopt;
        }
        return worker;
    }

    // Waits for a worker the reaper does not watch and forgets it: its
    // handle is closed and its status returned. A status that cannot be read
    // counts as exited 0, as waitpid's failure does on POSIX.
    neura::platform::ExitStatus reap_now(const Worker& worker) {
        (void)::WaitForSingleObject(worker.handle, INFINITE);
        std::lock_guard lock(pids_mutex_);
        const auto found = live_.find(worker.pid);
        if (found == live_.end()) return neura::platform::ExitStatus::exited(0);
        std::error_code error;
        const auto status = found->second.wait(std::chrono::milliseconds{0}, error);
        live_.erase(found);
        return status.value_or(neura::platform::ExitStatus::exited(0));
    }

    // Kills a worker that ran nothing and waits for it, here: it holds no
    // slot of its own, so it is gone before anything replaces it.
    void discard(Worker& worker) {
        kill_worker(worker.pid);
        worker.channel.reset();
        (void)reap_now(worker);
        ++metrics_.abnormal;
    }

    // Whether a socket is readable now: 1, 0, or -1 on an error.
    static int poll_now(neura::platform::native_socket socket) {
        pollfd entry{socket, POLLIN, 0};
        return ::WSAPoll(&entry, 1, 0);
    }
#else
    // Called with zygote_mutex_ held, or before any other thread runs.
    void start_zygote() {
        std::string problem;
        zygote_ = ZygoteClient::start(executable_, worker_arguments_, worker_environ_.data(), problem);
        if (!zygote_) log(4, {}, "the worker zygote did not start; starting workers with exec", {{"reason", problem}});
    }

    // A worker forked by the zygote, or -1. A zygote that has ended is
    // replaced, up to three times; after that, or when a new one does not
    // start, workers are started with exec.
    pid_t fork_from_zygote(int channel, bool refuse) {
        std::lock_guard lock(zygote_mutex_);
        const unsigned char flags = refuse ? ZygoteClient::refuse_assign_flag : 0;
        for (;;) {
            if (!zygote_) return -1;
            const pid_t pid = zygote_->fork_worker(channel, flags);
            if (pid > 0 || !zygote_->failed()) return pid;
            zygote_.reset();
            if (++zygote_restarts_ > 3) {
                log(4, {}, "the worker zygote ended again; starting workers with exec from now on");
                return -1;
            }
            log(4, {}, "the worker zygote ended; starting a new one");
            start_zygote();
        }
    }

    pid_t exec_worker(int channel, bool refuse) {
        std::vector<std::string> arguments{executable_.string(), "--worker"};
        if (refuse) arguments.emplace_back("--test-refuse-assign");
        arguments.insert(arguments.end(), worker_arguments_.begin(), worker_arguments_.end());
        std::vector<char*> argv;
        for (auto& argument : arguments) argv.push_back(argument.data());
        argv.push_back(nullptr);

        posix_spawn_file_actions_t actions;
        posix_spawn_file_actions_init(&actions);
        posix_spawn_file_actions_adddup2(&actions, channel, worker_channel_descriptor);
        // The image's console output goes to the host's standard error.
        posix_spawn_file_actions_adddup2(&actions, 2, 1);
        posix_spawnattr_t attributes;
        posix_spawnattr_init(&attributes);
#ifdef POSIX_SPAWN_CLOEXEC_DEFAULT
        // Apple: every descriptor the actions do not name is closed, even one
        // a library opened without close-on-exec. Elsewhere the host opens
        // all of its descriptors close-on-exec (accept4, SOCK_CLOEXEC,
        // O_CLOEXEC), so only 0-3 reach a worker.
        posix_spawnattr_setflags(&attributes, POSIX_SPAWN_CLOEXEC_DEFAULT);
        posix_spawn_file_actions_addinherit_np(&actions, 0);
        posix_spawn_file_actions_addinherit_np(&actions, 2);
#endif
        pid_t pid = -1;
        const int error =
            ::posix_spawn(&pid, executable_.c_str(), &actions, &attributes, argv.data(), worker_environ_.data());
        posix_spawnattr_destroy(&attributes);
        posix_spawn_file_actions_destroy(&actions);
        return error == 0 ? pid : -1;
    }

    std::optional<Worker> spawn() {
        int pair[2];
#if defined(SOCK_CLOEXEC) && defined(SOCK_NONBLOCK)
        // Both ends nonblocking from the start: neither side's channel then
        // has to ask and set it.
        constexpr bool nonblocking = true;
        if (::socketpair(AF_UNIX, SOCK_STREAM | SOCK_CLOEXEC | SOCK_NONBLOCK, 0, pair) != 0) return std::nullopt;
#else
        constexpr bool nonblocking = false;
        if (::socketpair(AF_UNIX, SOCK_STREAM, 0, pair) != 0) return std::nullopt;
        ::fcntl(pair[0], F_SETFD, FD_CLOEXEC);
        ::fcntl(pair[1], F_SETFD, FD_CLOEXEC);
#endif
        // dup2 onto the channel descriptor clears close-on-exec, except when
        // the descriptor is already that number.
        if (pair[1] == worker_channel_descriptor) {
            const int moved = ::fcntl(pair[1], F_DUPFD_CLOEXEC, worker_channel_descriptor + 1);
            ::close(pair[1]);
            pair[1] = moved;
        }
        const bool refuse = take_refusal();
        pid_t pid = fork_from_zygote(pair[1], refuse);
        if (pid < 0) pid = exec_worker(pair[1], refuse);
        ::close(pair[1]);
        if (pid < 0) {
            ::close(pair[0]);
            return std::nullopt;
        }
        {
            std::lock_guard lock(pids_mutex_);
            live_.insert(pid);
        }
        metrics_.often.add(Metrics::starts);
        Worker worker{pid, std::make_unique<Channel>(pair[0], worker::PeerRole::Host,
                                                     worker::server_identity(image_digest_), nonblocking)};
        // Here, off the request path when the worker is started ahead.
        worker.pidfd = Descriptor(open_pidfd(pid));
        worker::Hello hello;
        hello.role = worker::PeerRole::Host;
        hello.identity = worker::server_identity(image_digest_);
        if (worker.channel->greet(hello, Clock::now() + 10s) != Channel::Status::Ok) {
            log(4, {}, "request worker failed its greeting");
            discard(worker);
            return std::nullopt;
        }
        return worker;
    }

    // Kills a worker that ran nothing and waits for it, here: it holds no
    // slot of its own, so it is gone before anything replaces it.
    void discard(Worker& worker) {
        ::kill(worker.pid, SIGKILL);
        worker.channel.reset();
        int status = 0;
        while (::waitpid(worker.pid, &status, 0) < 0 && errno == EINTR) {}
        {
            std::lock_guard lock(pids_mutex_);
            live_.erase(worker.pid);
        }
        ++metrics_.abnormal;
    }

    // Waits here for a worker whose channel is closed, at most the grace
    // period the reaper gives one, then kills it. Its wait status.
    int await_exit(const Worker& worker) {
        const auto kill_at = Clock::now() + options_.grace;
        bool killed = false;
        for (;;) {
            int status = 0;
            {
                // With the pid set locked, kill_all never signals a reaped pid.
                std::lock_guard lock(pids_mutex_);
                pid_t done;
                do {
                    done = ::waitpid(worker.pid, &status, WNOHANG);
                } while (done < 0 && errno == EINTR);
                if (done != 0) {
                    live_.erase(worker.pid);
                    return status;
                }
            }
            const auto left = std::chrono::ceil<std::chrono::milliseconds>(kill_at - Clock::now()).count();
            if (left <= 0 && !killed) {
                ::kill(worker.pid, SIGKILL);
                killed = true;
            }
            // The descriptor is readable at the exit; without one, look every 2 ms.
            pollfd exit{worker.pidfd.get(), POLLIN, 0};
            const bool told = exit.fd >= 0;
            (void)::poll(&exit, told ? 1 : 0, told && !killed ? static_cast<int>(left) : 2);
        }
    }

    // Whether a descriptor is readable now: 1, 0, or -1 on an error.
    static int poll_now(int descriptor) {
        pollfd entry{descriptor, POLLIN, 0};
        return ::poll(&entry, 1, 0);
    }
#endif

    // A ready worker, or a new one. A ready worker whose channel is readable
    // has ended (it sends nothing after its greeting) and is discarded.
    std::optional<Worker> take_worker() {
        for (;;) {
            std::optional<Worker> worker;
            {
                std::lock_guard lock(ready_mutex_);
                if (!ready_.empty()) {
                    worker = std::move(ready_.front());
                    ready_.pop_front();
                }
            }
            ready_changed_.notify_all();
            if (!worker) return spawn();
            if (poll_now(worker->channel->descriptor()) == 0) return worker;
            log(3, {}, "a ready worker had ended; discarding it");
            ++metrics_.retried;
            discard(*worker);
        }
    }

    bool recycle(Worker& worker, Clock::time_point deadline) {
        if (draining.load() || Clock::now() >= deadline) return false;
        worker::Hello hello;
        hello.role = worker::PeerRole::Host;
        hello.identity = worker::server_identity(image_digest_);
        if (worker.channel->renew(hello, std::min(deadline, Clock::now() + options_.grace)) != Channel::Status::Ok)
            return false;
        std::lock_guard lock(ready_mutex_);
        if (draining.load() || ready_.size() + warming_ >= options_.ready_workers) return false;
        ready_.push_back(std::move(worker));
        ++metrics_.resets;
        return true;
    }

    // Keep S-2 greeted workers. With reuse, prewarm once and fill on
    // demand thereafter. Count the worker in flight against the idle cap.
    void keep_ready(std::stop_token stop) {
        std::size_t warmed = 0;
        for (;;) {
            {
                std::unique_lock lock(ready_mutex_);
                ready_changed_.wait(lock, [&] {
                    return stop.stop_requested() || draining.load() || ready_.size() < options_.ready_workers;
                });
                if (stop.stop_requested() || draining.load()) return;
                warming_ = 1;
            }
            auto worker = spawn();
            {
                std::lock_guard lock(ready_mutex_);
                warming_ = 0;
                if (worker) ready_.push_back(std::move(*worker));
            }
            if (!worker) {
                std::this_thread::sleep_for(100ms);
                continue;
            }
            if (options_.worker_requests > 1 && ++warmed >= options_.ready_workers) return;
        }
    }

    // Sends the assignment, then the request body as the client sends it,
    // then forwards the response to `writer` frame by frame, answering
    // calls, until Done, the deadline or the end of the channel.
    Outcome exchange(Worker& worker, const neura::nvm::ServerRequestView& request, http::RequestBody* body,
                     http::ResponseWriter& writer, Clock::time_point deadline, const WebRoute& route = {}) {
        Outcome outcome;
        auto& channel = *worker.channel;
        // A call answered at or past the deadline (a statement the deadline
        // interrupted) ends the request as timed out, in either phase. So
        // does a channel that fails once the deadline has passed: the worker,
        // whose own wait for the call's Return ends at the same deadline, may
        // have answered and exited before the interrupted statement returned.
        bool deadline_ended = false;
        const auto failed = [&] {
            outcome.timed_out = deadline_ended || channel.status() == Channel::Status::TimedOut ||
                                Clock::now() >= deadline;
            return outcome;
        };
        // The request's SQL leases; leaving this function, by any path,
        // rolls back and returns them.
        // A GET or HEAD request reads: every SQL connection it leases is
        // read-only at the database, whatever the handler's code does
        // (docs/runtime/Sql.md, "Read-only requests"). The startup check is
        // the application's own and is not a client request.
        const bool reads = request.kind != neura::nvm::ServerRequest::startup_check &&
                           (request.method == "GET" || request.method == "HEAD");
        const auto sql_session = sql_.session(deadline, reads);
        SessionHost::Request session(sessions_, request);
        const auto reply = [&](const std::vector<std::uint8_t>& call) {
            if (call.size() >= 8 && call[4] == worker::session_call_operation &&
                call[5] == 0 && call[6] == 0 && call[7] == 0) return session.answer(call);
            return is_sql_call(call) ? SqlHost::answer(sql_session.get(), call) : answer_call(call);
        };
        const auto assign = worker::encode_assign(sessions_.assignment(request));
        // A request without a body is assigned and ended in one write. Only
        // a worker that was not given the whole Assign cannot have run it.
        const bool no_body = request.body_length == 0;
        bool assigned = false;
        if ((no_body ? channel.send_without_body(assign, deadline, assigned)
                     : channel.send(FrameKind::Assign, assign, deadline)) != Channel::Status::Ok) {
            outcome.unassigned = !assigned && channel.status() != Channel::Status::TimedOut;
            return failed();
        }
        // While the body streams, the worker's calls are answered as they
        // arrive; its first response frame waits until the body has ended.
        std::optional<worker::Frame> stashed;
        // Answers the calls that have arrived; false when the channel ended.
        const auto answer_ready_calls = [&] {
            while (!stashed) {
                auto frame = channel.receive_ready();
                if (!frame) return channel.status() == Channel::Status::Ok;
                if (frame->kind == FrameKind::Call) {
                    if (channel.send(FrameKind::Return, reply(frame->body), deadline) != Channel::Status::Ok) {
                        return false;
                    }
                    if (Clock::now() >= deadline) {
                        deadline_ended = true;
                        return false;
                    }
                    continue;
                }
                stashed = std::move(frame);
                body->wake_on(http::no_wake);
            }
            return true;
        };
        const auto channel_readable = [&] { return poll_now(channel.descriptor()) > 0; };
        if (body) body->wake_on(channel.descriptor());
        while (body) {
            const auto piece = body->read();
            if (piece.status == http::RequestBody::Status::End) break;
            if (piece.status == http::RequestBody::Status::Woken) {
                if (!answer_ready_calls()) return failed();
                continue;
            }
            if (piece.status != http::RequestBody::Status::Data) {
                outcome.body_failed = true;
                return outcome;
            }
            for (auto rest = piece.data; !rest.empty();) {
                const auto size = std::min(rest.size(), worker::max_body_chunk_bytes);
                const auto* bytes = reinterpret_cast<const std::uint8_t*>(rest.data());
                if (channel.send(FrameKind::BodyChunk, std::span(bytes, size), deadline) != Channel::Status::Ok) {
                    return failed();
                }
                rest.remove_prefix(size);
            }
            // A client that keeps sending never lets read() wait, so calls are
            // also answered between pieces.
            if (!stashed && channel_readable() && !answer_ready_calls()) return failed();
        }
        if (body) body->wake_on(http::no_wake);
        if (!no_body && channel.send(FrameKind::BodyEnd, {}, deadline) != Channel::Status::Ok) return failed();
        bool started = false;
        bool history = false;
        bool discard_body = false;
        for (;;) {
            auto frame = stashed ? std::move(stashed) : channel.receive(deadline);
            stashed.reset();
            if (!frame) {
                if (channel.status() == Channel::Status::Failed) {
                    log(4, request.request_id, "request worker broke the protocol");
                }
                return failed();
            }
            switch (frame->kind) {
            case FrameKind::Head: {
                auto head = worker::decode_head(frame->body);
                if (!head || started) return outcome;
                if (head->body_length > static_cast<std::int64_t>(options_.limits.http.response_bytes)) {
                    outcome.too_large = true;
                    return outcome;
                }
                if (const auto code = session.finish(head->status, head->headers)) {
                    head->status = static_cast<std::uint32_t>(code);
                    head->headers = {{"Cache-Control", "private, no-store"}, {"Neura-Sensitive", "1"}};
                    head->body_length = 0;
                    discard_body = true;
                }
                std::vector<http::Header> fields;
                fields.reserve(head->headers.size());
                for (auto& [name, value] : head->headers) fields.push_back({std::move(name), std::move(value)});
                const auto length = head->body_length >= 0
                    ? std::optional<std::uint64_t>(static_cast<std::uint64_t>(head->body_length)) : std::nullopt;
                started = true;
                outcome.status = head->status;
                history = head->status == 404 && route.kind == WebRoute::Kind::History;
                if (history) break;
                if (writer.start(static_cast<int>(head->status), fields, length) != http::StreamStatus::Ready) {
                    outcome.client_failed = true;
                    return outcome;
                }
                break;
            }
            case FrameKind::BodyChunk:
                if (!started) return outcome;
                if (history || discard_body) break;
                if (writer.write(std::string_view(reinterpret_cast<const char*>(frame->body.data()),
                                                  frame->body.size())) != http::StreamStatus::Ready) {
                    outcome.client_failed = true;
                    return outcome;
                }
                break;
            case FrameKind::Call:
                if (channel.send(FrameKind::Return, reply(frame->body), deadline) != Channel::Status::Ok) {
                    return failed();
                }
                // A statement the deadline interrupted: the request is over.
                if (Clock::now() >= deadline) {
                    outcome.timed_out = true;
                    return outcome;
                }
                break;
            case FrameKind::Done:
                if (!started) return outcome;
                if (history) {
                    outcome.status = web_->respond(writer, route, options_.limits.http.response_bytes, image_digest_);
                } else if (writer.finish() != http::StreamStatus::Ready) {
                    outcome.client_failed = true;
                    return outcome;
                }
                outcome.done = true;
                return outcome;
            default:
                break;
            }
        }
    }

    void finish_handle_outcome(const neura::nvm::ServerRequestView& request, const Outcome& outcome, bool cancelled,
                               http::ResponseWriter& writer) {
        const bool in_process = options_.isolation == HostOptions::IsolationMode::InProcess;
        if (cancelled) {
            log(3, request.request_id, in_process ? "the client cancelled the request"
                                                  : "the client cancelled the request; worker killed");
            return;
        }
        if (outcome.timed_out) {
            ++metrics_.timeouts;
            log(4, request.request_id, in_process ? "request deadline passed"
                                                  : "request deadline passed; worker killed");
        } else if (outcome.too_large) {
            log(4, request.request_id, "response body exceeds S-7");
        } else if (outcome.body_failed) {
            log(3, request.request_id, in_process ? "the request body could not be read"
                                                  : "the request body could not be read; worker killed");
        } else if (outcome.client_failed) {
            log(3, request.request_id, in_process ? "the client stopped receiving the response"
                                                  : "the client stopped receiving the response; worker killed");
        } else if (!outcome.done) {
            log(4, request.request_id, writer.started()
                                           ? (in_process ? "handler ended inside its response; connection closed"
                                                         : "worker ended inside its response; connection closed")
                                           : (in_process ? "handler ended without a response"
                                                         : "worker ended without a response"));
        }
        if (writer.started()) {
            count_response(outcome.done ? static_cast<int>(outcome.status) : 500);
            return;
        }
        if (outcome.body_failed) return; // The connection answers the body's failure.
        const int status = outcome.timed_out ? 504 : 500;
        count_response(status);
        write_buffered(writer, error_response(status));
    }

    class InProcessServerExchange final : public neura::nvm::ServerExchange {
    public:
        InProcessServerExchange(Host& host, const neura::nvm::ServerRequestView& request,
                                std::optional<neura::nvm::ServerRequest> filtered, http::RequestBody* body,
                                http::ResponseWriter& writer, Clock::time_point deadline, const WebRoute& route,
                                SessionHost::Request& session_req, Outcome& outcome, std::atomic<bool>& cancelled)
            : host_(host), request_(request), filtered_(std::move(filtered)), body_(body), writer_(writer),
              deadline_(deadline), route_(route), session_req_(session_req), outcome_(outcome),
              cancelled_(cancelled) {}

        // ApplicationServices accepts just one next() per assignment.
        std::optional<neura::nvm::ServerRequestView> peek_next() override {
            return filtered_ ? neura::nvm::ServerRequestView(*filtered_) : request_;
        }
        std::optional<neura::nvm::ServerRequest> next() override {
            return filtered_ ? std::move(filtered_) : std::optional(request_.copy());
        }

        std::uint32_t read_body(std::size_t max, std::string& out) override {
            std::string_view bytes;
            const auto code = take_body(max, bytes);
            if (code == 0) out.assign(bytes);
            return code;
        }
        bool view_body(std::size_t max, std::string_view& out, std::uint32_t& code) override {
            code = take_body(max, out);
            return true;
        }

    private:
        // The bytes stay where they are, in the connection's buffer or in
        // pending_, until the next call.
        std::uint32_t take_body(std::size_t max, std::string_view& out) {
            std::lock_guard lock(mutex_);
            if (cancelled_.load(std::memory_order_acquire)) return neura::nvm::host_error::connection_reset;
            if (Clock::now() >= deadline_) {
                outcome_.timed_out = true;
                return neura::nvm::host_error::timed_out;
            }
            while (pending_.size() == offset_ && !body_ended_) {
                if (!body_) {
                    body_ended_ = true;
                    break;
                }
                const auto piece = body_->read();
                if (piece.status == http::RequestBody::Status::Woken) {
                    if (cancelled_.load(std::memory_order_acquire)) {
                        body_ended_ = true;
                        body_broken_ = true;
                        return neura::nvm::host_error::connection_reset;
                    }
                    if (Clock::now() >= deadline_) {
                        body_ended_ = true;
                        body_broken_ = true;
                        outcome_.timed_out = true;
                        return neura::nvm::host_error::timed_out;
                    }
                    continue;
                }
                if (piece.status == http::RequestBody::Status::End) {
                    body_ended_ = true;
                    break;
                }
                if (piece.status == http::RequestBody::Status::Data) {
                    // What fits goes to the caller at once.
                    const auto count = std::min(max, piece.data.size());
                    out = piece.data.substr(0, count);
                    pending_.assign(piece.data.substr(count));
                    offset_ = 0;
                    return 0;
                }
                body_ended_ = true;
                body_broken_ = true;
                if (piece.status == http::RequestBody::Status::TimedOut) {
                    outcome_.timed_out = true;
                    return neura::nvm::host_error::timed_out;
                }
                outcome_.body_failed = true;
                return neura::nvm::host_error::connection_reset;
            }
            if (pending_.size() == offset_ && body_broken_) {
                return outcome_.timed_out ? neura::nvm::host_error::timed_out
                                          : neura::nvm::host_error::connection_reset;
            }
            const auto count = std::min(max, pending_.size() - offset_);
            out = std::string_view(pending_).substr(offset_, count);
            offset_ += count;
            return 0;
        }

    public:

        std::uint32_t respond(std::uint32_t status, const neura::nvm::HeaderPairs& headers, std::string_view body,
                              bool complete) override {
            using Pairs = neura::nvm::HeaderPairs;
            return respond_view(status, {&headers, headers.size(), [](const void* from, std::size_t i) {
                const auto& [name, value] = (*static_cast<const Pairs*>(from))[i];
                return std::pair<std::string_view, std::string_view>(name, value);
            }}, body, complete);
        }

        std::uint32_t respond_fields(std::uint32_t status, std::span<const neura::nvm::HostValue> fields,
                                     std::string_view body, bool complete) override {
            return respond_view(status, {fields.data(), fields.size() / 2, [](const void* from, std::size_t i) {
                const auto* flat = static_cast<const neura::nvm::HostValue*>(from);
                return std::pair<std::string_view, std::string_view>(flat[2 * i].bytes, flat[2 * i + 1].bytes);
            }}, body, complete);
        }

        std::uint32_t respond_views(std::uint32_t status, std::span<const std::string_view> fields,
                                    std::string_view body, bool complete) override {
            return respond_view(status, {fields.data(), fields.size() / 2, [](const void* from, std::size_t i) {
                const auto* flat = static_cast<const std::string_view*>(from);
                return std::pair(flat[2 * i], flat[2 * i + 1]);
            }}, body, complete);
        }

    private:
        // The host's own keys, which no program reads.
        static bool hidden_config(std::string_view key) {
            return key.starts_with("sql.") || key.starts_with("auth.") || key.starts_with("sessions.") ||
                   key.find('\0') != key.npos;
        }

        std::uint32_t respond_view(std::uint32_t status, http::FieldView headers, std::string_view body, bool complete) {
            std::lock_guard lock(mutex_);
            if (cancelled_.load(std::memory_order_acquire)) return neura::nvm::host_error::connection_reset;
            if (Clock::now() >= deadline_) {
                outcome_.timed_out = true;
                return neura::nvm::host_error::timed_out;
            }
            if (started_) return neura::nvm::host_error::invalid_input;
            if (complete && body.size() > host_.options_.limits.http.response_bytes) {
                outcome_.too_large = true;
                return neura::nvm::host_error::too_large;
            }
            std::vector<http::Header> fields; // When they are not those of the program.
            if (!session_req_.needs_finish()) {
                session_req_.mark_finished();
            } else {
                neura::nvm::HeaderPairs out_headers;
                out_headers.reserve(headers.count);
                for (std::size_t i = 0; i < headers.count; ++i) {
                    const auto [name, value] = headers[i];
                    out_headers.emplace_back(name, value);
                }
                if (const auto code = session_req_.finish(status, out_headers)) {
                    status = static_cast<std::uint32_t>(code);
                    out_headers = {{"Cache-Control", "private, no-store"}, {"Neura-Sensitive", "1"}};
                    complete = true;
                    body = {};
                    discard_body_ = true;
                }
                fields.reserve(out_headers.size());
                for (auto& [name, value] : out_headers) fields.push_back({std::move(name), std::move(value)});
                headers = http::FieldView::of(fields);
            }
            const auto length = complete ? std::optional<std::uint64_t>(body.size()) : std::nullopt;
            started_ = true;
            outcome_.status = status;
            history_ = status == 404 && route_.kind == WebRoute::Kind::History;
            if (!history_) {
                if (writer_.start_fields(static_cast<int>(status), headers, length) != http::StreamStatus::Ready) {
                    outcome_.client_failed = true;
                    return neura::nvm::host_error::connection_reset;
                }
                if (!body.empty() && !discard_body_) {
                    if (writer_.write(body) != http::StreamStatus::Ready) {
                        outcome_.client_failed = true;
                        return neura::nvm::host_error::connection_reset;
                    }
                }
            }
            return complete ? close_body_unlocked(true) : 0;
        }

    public:

        std::uint32_t write_body(std::string_view bytes) override {
            std::lock_guard lock(mutex_);
            if (cancelled_.load(std::memory_order_acquire)) return neura::nvm::host_error::connection_reset;
            if (Clock::now() >= deadline_) {
                outcome_.timed_out = true;
                return neura::nvm::host_error::timed_out;
            }
            if (!started_ || closed_) return neura::nvm::host_error::invalid_input;
            if (history_ || discard_body_ || bytes.empty()) return 0;
            if (writer_.write(bytes) != http::StreamStatus::Ready) {
                outcome_.client_failed = true;
                return neura::nvm::host_error::connection_reset;
            }
            return 0;
        }

        std::uint32_t close_body() override {
            std::lock_guard lock(mutex_);
            return close_body_unlocked();
        }

        std::optional<std::string> config(std::string_view key) override {
            std::string value;
            if (!config_into(key, value)) return std::nullopt;
            return value;
        }

        bool config_into(std::string_view key, std::string& value) override {
            return !hidden_config(key) && host_.lookup_config_into(key, value);
        }

        std::optional<std::string_view> view_config(std::string_view key, std::string& storage) override {
            if (hidden_config(key)) return std::nullopt;
            return host_.view_config(key, storage);
        }

        std::uint32_t session(neura::nvm::SessionOperation op, std::string_view policy, std::string_view identity,
                              std::string& principal) override {
            std::lock_guard lock(mutex_);
            if (cancelled_.load(std::memory_order_acquire)) return neura::nvm::host_error::connection_reset;
            if (Clock::now() >= deadline_) {
                outcome_.timed_out = true;
                return neura::nvm::host_error::timed_out;
            }
            if (op != neura::nvm::SessionOperation::Validate) sensitive_ = true;
            return session_req_.answer(op, policy, identity, principal);
        }

        void log(std::uint32_t level, std::string_view message, const neura::nvm::HeaderPairs& fields) override {
            bool sensitive = false;
            std::vector<std::string> listed;
            {
                std::lock_guard lock(mutex_);
                sensitive = sensitive_;
                if (!sensitive && !credentials_) {
                    if (const auto setting = host_.lookup_config("log.credential_cookies")) {
                        listed = neura::nvm::CredentialHeaders::cookie_names(*setting).value_or(
                            std::vector<std::string>{});
                    }
                    credentials_.emplace(std::move(listed));
                    credentials_->collect_request(request_.headers);
                }
            }
            if (sensitive) {
                host_.log(level, request_.request_id, "[redacted]", {});
                return;
            }
            const auto redact = [&](std::string_view text) {
                const bool cut = text.size() > max_log_record_bytes;
                if (cut) {
                    text = text.substr(0, max_log_record_bytes);
                    while (!text.empty() && (static_cast<unsigned char>(text.back()) & 0xc0) == 0x80) {
                        text.remove_suffix(1);
                    }
                    if (!text.empty() && static_cast<unsigned char>(text.back()) >= 0xc0) text.remove_suffix(1);
                }
                return credentials_->redact(text, cut);
            };
            neura::nvm::HeaderPairs kept;
            kept.reserve(std::min<std::size_t>(fields.size(), 64));
            std::size_t total = 0;
            for (const auto& [name, value] : fields) {
                if (total > max_log_record_bytes) {
                    kept.emplace_back("truncated", "true");
                    break;
                }
                kept.emplace_back(redact(name), redact(value));
                total += kept.back().first.size() + kept.back().second.size();
            }
            host_.log(level, request_.request_id, redact(message), kept);
        }

        std::uint32_t metric(std::string_view name, std::uint32_t kind, std::int64_t value) override {
            return worker::apply_metric(name, kind, value, host_.application_metrics_, host_.metrics_mutex_);
        }

    private:
        // `sent`: the whole answer has been written, with its length. The
        // client has all of it, so a deadline that passed meanwhile does not
        // undo it: the connection would close without having said so.
        std::uint32_t close_body_unlocked(bool sent = false) {
            if (closed_) return 0;
            closed_ = true;
            if (!sent || history_) {
                if (cancelled_.load(std::memory_order_acquire)) return neura::nvm::host_error::connection_reset;
                if (Clock::now() >= deadline_) {
                    outcome_.timed_out = true;
                    return neura::nvm::host_error::timed_out;
                }
            }
            if (!started_) return neura::nvm::host_error::invalid_input;
            if (history_) {
                outcome_.status = host_.web_->respond(writer_, route_, host_.options_.limits.http.response_bytes,
                                                      host_.image_digest_);
            } else if (writer_.finish() != http::StreamStatus::Ready) {
                outcome_.client_failed = true;
                return neura::nvm::host_error::connection_reset;
            }
            outcome_.done = true;
            return 0;
        }

        std::mutex mutex_;
        Host& host_;
        const neura::nvm::ServerRequestView request_;
        std::optional<neura::nvm::ServerRequest> filtered_;
        http::RequestBody* body_ = nullptr;
        http::ResponseWriter& writer_;
        Clock::time_point deadline_;
        const WebRoute& route_;
        SessionHost::Request& session_req_;
        Outcome& outcome_;
        std::atomic<bool>& cancelled_;
        std::string pending_;
        std::size_t offset_ = 0;
        bool body_ended_ = false;
        bool body_broken_ = false;
        bool started_ = false;
        bool history_ = false;
        bool discard_body_ = false;
        bool closed_ = false;
        bool sensitive_ = false;
        std::optional<neura::nvm::CredentialHeaders> credentials_;
    };

    class InProcessSqlExchange final : public neura::nvm::SqlExchange {
    public:
        explicit InProcessSqlExchange(std::shared_ptr<neura::sql::Session> session) : session_(std::move(session)) {}

        neura::nvm::SqlAnswer call(neura::nvm::SqlOperation operation,
                                   const std::vector<neura::nvm::HostValue>& arguments) override {
            // The providers and the pools give the loop away where they wait.
            const Turn turn(*this);
            return SqlHost::call(session_.get(), operation, arguments);
        }

    private:
        // One call at a time. The mutex is not held across the call: a
        // request that waits in it may end it on another thread. (A
        // std::binary_semaphore makes a system call at each release.)
        struct Turn {
            InProcessSqlExchange& exchange;
            explicit Turn(InProcessSqlExchange& owner) : exchange(owner) {
                std::unique_lock lock(exchange.mutex_);
                exchange.free_.wait(lock, [this] { return !exchange.busy_; });
                exchange.busy_ = true;
            }
            ~Turn() {
                std::lock_guard lock(exchange.mutex_);
                exchange.busy_ = false;
                exchange.free_.notify_one();
            }
            Turn(const Turn&) = delete;
            Turn& operator=(const Turn&) = delete;
        };

        std::shared_ptr<neura::sql::Session> session_;
        std::mutex mutex_;
        std::condition_variable free_;
        bool busy_ = false;
    };

    // Whether a host service of an in-process run returns without waiting for
    // anything but the client's connection, whose waits have their own hook.
    // Nor may one leave work behind, as a fetch or a TLS connect does: the end
    // of the run waits for that, and nothing gives the loop away there.
    static bool returns_at_once(std::string_view name) {
        return name.starts_with("neura.http.server.") || name.starts_with("neura.app.") ||
               name.starts_with("neura.sql.") || // Its providers and pools decide.
               name.starts_with("neura.entropy.") || name.starts_with("neura.memory.lock.") ||
               name.starts_with("neura.console.write") || name == "neura.clock.wall" ||
               name == "neura.clock.monotonic" || name == "neura.env.get" || name == "neura.process.exit" ||
               name == "neura.process.generation";
    }

    // Any other service: its caller may wait in it, so an executor thread
    // gives its loop away first.
    class WaitingService final : public neura::nvm::HostService {
    public:
        explicit WaitingService(neura::nvm::HostService& service) : service_(service) {}
        const neura::nvm::HostSignature& signature() const override { return service_.signature(); }
        neura::nvm::HostCompletion invoke(const neura::nvm::HostRequest& request) override {
            neura::platform::before_blocking();
            return service_.invoke(request);
        }
        bool overlapping() const override { return service_.overlapping(); }
        bool cancellable() const override { return service_.cancellable(); }
        std::variant<neura::nvm::HostCompletion, neura::nvm::PendingOperation> begin(
            const neura::nvm::HostRequest& request) override {
            // A fetch waits in the run, and gives the loop away itself for the
            // exchanges that need a thread (http_fetch_provider.cpp).
            if (service_.signature().name != "neura.http.fetch") neura::platform::before_blocking();
            return service_.begin(request);
        }
        neura::nvm::BackgroundWork* background() const override { return service_.background(); }

    private:
        neura::nvm::HostService& service_;
    };

    // What an in-process run needs besides its request: the host registry,
    // the image's bindings and a clean VM baseline. A request leases one for
    // its run, so there are at most S-1 whatever the number of connections
    // and threads, and a new connection's first request finds a warm one.
    // Between requests a slot holds no request state: the lease ends the run
    // (files, sockets, secrets, modules) and detaches the exchanges, and the
    // runner resets the VM before the next run or drops it.
    struct RunnerSlot {
        std::unique_ptr<neura::runner::Host> host; // Built by the first request that leases the slot.
        std::deque<WaitingService> waiting; // With executors: around the services in `bindings` that wait.
        neura::nvm::Bindings bindings;
        neura::nvm::ReusableRunner runner; // Refers to `host`'s services through `bindings`: destroyed first.
    };

    class RunnerLease {
    public:
        explicit RunnerLease(Host& host) : host_(host), slot_(host.runner_slots_.take()) {}
        RunnerLease(const RunnerLease&) = delete;
        RunnerLease& operator=(const RunnerLease&) = delete;
        ~RunnerLease() {
            if (slot_->host) {
                neura::runner::end_run(*slot_->host);
                slot_->host->application.reset(nullptr, false, false);
                if (host_.sql_.enabled()) slot_->host->sql.reset(nullptr, false);
            }
            // A slot whose run trapped or threw is destroyed.
            if (keep_) host_.runner_slots_.give(std::move(slot_));
            else host_.runner_slots_.discard(std::move(slot_));
        }

        RunnerSlot& slot() { return *slot_; }
        void keep() { keep_ = true; }

    private:
        Host& host_;
        std::unique_ptr<RunnerSlot> slot_;
        bool keep_ = false;
    };

    Outcome serve_in_process(const neura::nvm::ServerRequestView& request, http::RequestBody* body,
                             http::ResponseWriter& writer, Clock::time_point deadline, const WebRoute& route,
                             std::atomic<bool>& cancelled, int* run_status = nullptr) try {
        const bool sql_enabled = sql_.enabled();
        const bool reads = request.kind != neura::nvm::ServerRequest::startup_check &&
                           (request.method == "GET" || request.method == "HEAD");
        const auto sql_session = sql_enabled ? sql_.session(deadline, reads) : nullptr;
        SessionHost::Request session(sessions_, request);
        Outcome outcome;
        std::optional<neura::nvm::ServerRequest> filtered;
        if (SessionHost::needs_filtering(request)) filtered = sessions_.assignment(request);
        InProcessServerExchange exchange(*this, request, std::move(filtered), body, writer, deadline,
                                         route, session, outcome, cancelled);
        std::optional<InProcessSqlExchange> sql_exchange;
        if (sql_enabled) sql_exchange.emplace(sql_session);
        neura::nvm::Capabilities caps = options_.capabilities;
        caps.clock = true;
        caps.entropy = true;
        caps.native = false;
        caps.http_server = true;
        caps.app = true;
        caps.sql = sql_enabled;
        neura::nvm::RunLimits limits;
        neura::nvm::TaskDumpRequest local_dump;
        limits.task_dump = &local_dump;
        limits.request_deadline = std::chrono::duration_cast<std::chrono::nanoseconds>(
            deadline.time_since_epoch()).count();
        limits.request_cancelled = &cancelled;
        limits.scheduler_mode = options_.scheduler_mode;
        limits.parallel_config.workers = options_.scheduler_workers;
        limits.scheduler_metrics = scheduler_metrics_.get();
        if (inproc_tier_cache_) limits.tier_cache = inproc_tier_cache_.get();
        if (options_.max_steps) limits.max_steps = *options_.max_steps;
        if (options_.worker_tier) limits.tier = *options_.worker_tier;
        if (options_.worker_jit && !neura::jit::parse_mode(*options_.worker_jit, limits.jit)) {
            return outcome;
        }
        metrics_.often.add(Metrics::starts);
        const std::vector<std::string> arguments;
        int status = 0;
        if (!options_.record_directory) {
            // A slot of the runner pool, returned before this request's S-1
            // slot is, so the pool never holds more slots than S-1.
            RunnerLease lease(*this);
            auto& slot = lease.slot();
            if (!slot.host) {
                slot.host = std::make_unique<neura::runner::Host>(
                    caps, &exchange, options_.limits.http.response_bytes,
                    sql_exchange ? &*sql_exchange : nullptr, inproc_image_.get());
                slot.host->services.hide_environment([this](std::string_view name) { return secret_variable(name); });
                if (inproc_dns_pool_) slot.host->services.attach_post_fork_dns_pool(inproc_dns_pool_);
                if (inproc_fs_pool_) slot.host->services.attach_post_fork_fs_pool(inproc_fs_pool_);
                slot.bindings = neura::nvm::bind(*inproc_image_, slot.host->registry);
                if (options_.executors > 0) {
                    for (auto*& service : slot.bindings.services) {
                        if (service == nullptr || returns_at_once(service->signature().name)) continue;
                        service = &slot.waiting.emplace_back(*service);
                    }
                }
            }
            auto& run_host = *slot.host;
            run_host.application.reset(&exchange, caps.http_server, caps.app, options_.limits.http.response_bytes);
            if (sql_enabled) run_host.sql.reset(&*sql_exchange, true);
            run_host.services.set_request_deadline(limits.request_deadline);
            // These wait in the run itself while every task does. The
            // reference scheduler leaves such a wait to the event loop or
            // gives the loop away then (PendingRequests::wait).
            if (options_.scheduler_mode == neura::nvm::SchedulerMode::Parallel || slot.bindings.background_work.value_or(true)) {
                neura::platform::before_blocking();
            }
            const auto result = neura::runner::run_bound_reusable(
                slot.runner, *inproc_image_, run_host, slot.bindings, limits, false);
            // Only a run that ended normally leaves its slot to the next request.
            if (result.completed) lease.keep();
            if (!result.completed) {
                std::cerr << argument_path(options_.image) << ": trap: "
                          << neura::nvm::describe(result.trap, *inproc_image_) << '\n';
                status = neura::nvm::exit_status(result.trap);
            } else {
                status = result.status;
            }
        } else {
            neura::platform::before_blocking(); // The trace is written before the run ends.
            neura::runner::Host run_host(caps, &exchange, options_.limits.http.response_bytes,
                                         sql_exchange ? &*sql_exchange : nullptr, inproc_image_.get());
            run_host.services.hide_environment([this](std::string_view name) { return secret_variable(name); });
            if (inproc_dns_pool_) run_host.services.attach_post_fork_dns_pool(inproc_dns_pool_);
            if (inproc_fs_pool_) run_host.services.attach_post_fork_fs_pool(inproc_fs_pool_);
            neura::runner::RunOptions run_options;
            run_options.limits = limits;
            run_host.services.set_request_deadline(run_options.limits.request_deadline);
            run_options.record = *options_.record_directory / (std::string(request.request_id) + ".trace");
            const std::string id(request.request_id);
            run_options.record_refused = [this, id](const std::string& reason) {
                log(2, id, "no trace recorded", {{"reason", reason}});
            };
            status = neura::runner::run(*inproc_image_, run_host, arguments, run_options,
                                        argument_path(options_.image), inproc_image_bytes_);
        }
        if (run_status) *run_status = status;
        if (!outcome.done && Clock::now() >= deadline) outcome.timed_out = true;
        if (status != 0 && !cancelled.load(std::memory_order_acquire) && !outcome.timed_out) {
            ++metrics_.abnormal;
        }
        return outcome;
    } catch (...) {
        if (run_status) *run_status = 70;
        Outcome failed;
        failed.timed_out = Clock::now() >= deadline;
        if (!failed.timed_out && !cancelled.load()) ++metrics_.abnormal;
        return failed;
    }

    std::optional<std::string> lookup_config(std::string_view key) const {
        std::string value;
        if (!lookup_config_into(key, value)) return std::nullopt;
        return value;
    }

    // Writes the value of `key` over `value`. Whether there is one.
    bool lookup_config_into(std::string_view key, std::string& value) const {
        const auto found = view_config(key, value);
        if (!found) return false;
        if (found->data() != value.data()) value.assign(*found);
        return true;
    }

    // The value of `key`: in config_, or a copy in `storage` of an
    // environment variable, which something else may change.
    std::optional<std::string_view> view_config(std::string_view key, std::string& storage) const {
        if (options_.env_prefix) {
            const std::string env_key = *options_.env_prefix + std::string(key);
#ifdef _WIN32
            // GetEnvironmentVariableW (W18): names match without case,
            // and a value that is not text is left out.
            std::error_code error;
            const auto held = neura::platform::get_env(env_key, error);
            const char* text = held ? held->c_str() : nullptr;
#else
            const char* text = std::getenv(env_key.c_str());
#endif
            if (text && !secret_variable(env_key)) {
                storage = text;
                return storage;
            }
        }
        const auto found = config_.find(key);
        if (found == config_.end()) return std::nullopt;
        return found->second;
    }

    // A call of the worker that is not SQL (worker_calls.hpp): a
    // configuration lookup gives the environment variable <prefix><key>,
    // unless it holds a secret of the host, or else the file and
    // command-line value.
    std::vector<std::uint8_t> answer_call(const std::vector<std::uint8_t>& body) {
        const auto lookup = [this](const std::string& key) { return lookup_config(key); };
        return worker::answer_call(body, lookup, application_metrics_, metrics_mutex_);
    }

    void count_response(int status) {
        const auto index = static_cast<std::size_t>(std::clamp(status / 100, 1, 5) - 1);
        metrics_.often.add(index);
    }

    // The Prometheus text exposition of the host's counters and the
    // application's metrics.
    std::string metrics_text() {
        std::string text;
        const auto add = [&](std::string_view name, std::string_view type, std::string_view help,
                             const std::vector<std::pair<std::string, std::uint64_t>>& samples) {
            text += "# HELP ";
            text += name;
            text += ' ';
            text += help;
            text += "\n# TYPE ";
            text += name;
            text += ' ';
            text += type;
            text += '\n';
            for (const auto& [labels, value] : samples) {
                text += name;
                text += labels;
                text += ' ';
                text += std::to_string(value);
                text += '\n';
            }
        };
        std::vector<std::pair<std::string, std::uint64_t>> classes;
        for (std::size_t i = 0; i < Metrics::starts; ++i) {
            classes.emplace_back("{class=\"" + std::to_string(i + 1) + "xx\"}", metrics_.often.load(i));
        }
        add("neura_http_responses_total", "counter", "Responses by status class.", classes);
        add("neura_http_rejected_total", "counter", "Requests answered 503 by admission (S-1, S-3) or the drain.",
            {{"", metrics_.rejected.load()}});
        add("neura_http_timeouts_total", "counter", "Requests past their deadline (S-8).", {{"", metrics_.timeouts.load()}});
        add("neura_worker_starts_total", "counter", "Request workers started.", {{"", metrics_.often.load(Metrics::starts)}});
        add("neura_worker_resets_total", "counter", "Clean workers returned to the ready queue.",
            {{"", metrics_.resets.load()}});
        add("neura_worker_abnormal_exits_total", "counter", "Workers that trapped, failed or were killed.",
            {{"", metrics_.abnormal.load()}});
        add("neura_worker_retries_total", "counter", "Requests given a new worker because the ready one had ended.",
            {{"", metrics_.retried.load()}});
        std::size_t running = 0;
        std::size_t waiting = 0;
        {
            std::lock_guard lock(admission_mutex_);
            running = shared_.running;
            waiting = waiting_;
        }
        std::size_t ready = 0;
        {
            std::lock_guard lock(ready_mutex_);
            ready = ready_.size();
        }
        add("neura_http_in_flight", "gauge", "Requests being answered.", {{"", shared_.in_flight.load()}});
        if (options_.isolation == HostOptions::IsolationMode::InProcess) {
            const auto [built, free] = runner_slots_.count();
            const auto busy = built - std::min(built, free);
            add("neura_inproc_runner_slots_built", "gauge", "In-process runner slots that exist, at most S-1.",
                {{"", built}});
            add("neura_inproc_runner_slots_busy", "gauge", "In-process runner slots serving a request.", {{"", busy}});
#ifdef __linux__
            if (const auto* reactor = reactor_.load(std::memory_order_acquire)) {
                const auto stats = reactor->stats();
                add("neura_inproc_executor_connections", "gauge", "Connections the event loops hold.",
                    {{"", stats.connections}});
                add("neura_inproc_executor_threads", "gauge", "Threads of the event loops, their waiting requests and spares.",
                    {{"", stats.threads}});
                add("neura_inproc_executor_handoffs_total", "counter",
                    "Event loops that changed threads: before a wait, and because of a long request.",
                    {{"{cause=\"wait\"}", stats.handed_over}, {"{cause=\"long\"}", stats.taken_over}});
                add("neura_inproc_executor_suspensions_total", "counter",
                    "Waits of requests that kept no thread meanwhile.", {{"", stats.suspended}});
                add("neura_inproc_executor_moves_total", "counter",
                    "Connections that a busy event loop gave to an idle one.", {{"", stats.moved}});
            }
#endif
        }
        add("neura_workers_running", "gauge", "Worker slots in use (S-1): a slot is held until its worker is reaped.",
            {{"", running}});
        add("neura_workers_ready", "gauge", "Started workers waiting for a request (S-2).", {{"", ready}});
        add("neura_requests_waiting", "gauge", "Requests waiting for a worker (S-3).", {{"", waiting}});
        add("neura_ready", "gauge", "1 after the startup check while not draining.",
            {{"", ready_for_requests_.load() && !draining.load() ? 1u : 0u}});
        add("neura_server_isolation_in_process", "gauge",
            "1 when running requests in-process rather than worker processes.",
            {{"", options_.isolation == HostOptions::IsolationMode::InProcess ? 1u : 0u}});
        add("neura_server_snapshot_init_active", "gauge",
            "1 when shared pre-initialized image/tier or zygote snapshot initialization is active.",
            {{"", snapshot_init_active_ ? 1u : 0u}});
        if (scheduler_metrics_) text += scheduler_metrics_->format_prometheus("neura_server_nvm_");
        std::lock_guard lock(metrics_mutex_);
        for (const auto& [name, entry] : application_metrics_) {
            text += "# TYPE " + name + (entry.kind == 1 ? " counter\n" : " gauge\n");
            text += name + ' ' + std::to_string(entry.value) + '\n';
        }
        return text;
    }

#ifdef _WIN32
    struct Exiting {
        worker_pid pid;
        std::string id;
        bool answered;
        std::string peer; // The client whose S-1 slot it holds until it is reaped.
        Clock::time_point kill_at;
        // The thread pool's wait for the worker's exit, which wakes the
        // reaper; null when it could not be registered (the reaper then
        // looks every 2 ms).
        HANDLE wait = nullptr;
        bool killed = false;
    };

    void hand_to_reaper(worker_pid pid, std::string id, bool answered, std::string peer) {
        {
            std::lock_guard lock(reap_mutex_);
            exiting_.push_back({pid, std::move(id), answered, std::move(peer), Clock::now() + options_.grace});
        }

        wake_reaper();
    }

    void wake_reaper() {
        const char byte = 1;
        (void)::send(wake_[1], &byte, 1, 0); // A full socket already wakes it.
    }

    // Runs on a thread of the pool when a watched worker has exited.
    static void CALLBACK worker_exited(void* context, BOOLEAN timed_out) {
        (void)timed_out;
        static_cast<Host*>(context)->wake_reaper();
    }

    void watch(Exiting& entry) {
        std::lock_guard lock(pids_mutex_);
        const auto found = live_.find(entry.pid);
        if (found == live_.end() ||
            !::RegisterWaitForSingleObject(&entry.wait, found->second.native_handle(), worker_exited, this, INFINITE,
                                           WT_EXECUTEONLYONCE)) {
            entry.wait = nullptr;
        }
    }

    // Waits for every finished worker as it exits (its wait callback wakes
    // the reaper), releases the S-1 slot it held, and logs traps and
    // failures. A worker that does not exit within the grace period is
    // killed. The workers' handles are not waited on here: WSAPoll waits on
    // sockets only, and a WaitForMultipleObjects would be limited to 64.
    void reap(std::stop_token stop) {
        std::vector<Exiting> pending;
        for (;;) {
            {
                std::lock_guard lock(reap_mutex_);
                for (auto& entry : exiting_) {
                    watch(entry);
                    pending.push_back(std::move(entry));
                }
                exiting_.clear();
            }
            const bool stopping = stop.stop_requested();
            if (stopping && pending.empty()) return;
            const auto now = Clock::now();
            std::erase_if(pending, [&](Exiting& entry) {
                if (!finish(entry)) {
                    if (!entry.killed && (stopping || now >= entry.kill_at)) {
                        kill_worker(entry.pid);
                        entry.killed = true;
                    }
                    return false;
                }
                return true;
            });
            auto next = now + 1s;
            bool unwatched = false;
            for (const auto& entry : pending) {
                if (entry.wait == nullptr) unwatched = true;
                if (!entry.killed) next = std::min(next, entry.kill_at);
            }
            auto timeout = std::chrono::ceil<std::chrono::milliseconds>(next - Clock::now()).count();
            if (unwatched) timeout = std::min<long long>(timeout, 2);
            pollfd watched{wake_[0], POLLIN, 0};
            (void)::WSAPoll(&watched, 1, static_cast<int>(std::max<long long>(0, timeout)));
            if (watched.revents != 0) {
                char drain[64];
                while (::recv(wake_[0], drain, sizeof drain, 0) > 0) {}
            }
        }
    }

    // Reaps the worker if it has exited: true when it is gone. Its wait is
    // unregistered (after its callback, if that runs) before its handle
    // closes.
    bool finish(Exiting& entry) {
        std::optional<neura::platform::ExitStatus> status;
        {
            // With the set locked, kill_all never uses a closed handle.
            std::lock_guard lock(pids_mutex_);
            const auto found = live_.find(entry.pid);
            if (found != live_.end()) {
                std::error_code error;
                status = found->second.wait(std::chrono::milliseconds{0}, error);
                if (!status && !error) return false;
            }
            if (entry.wait != nullptr) {
                (void)::UnregisterWaitEx(entry.wait, INVALID_HANDLE_VALUE);
                entry.wait = nullptr;
            }
            if (found != live_.end()) live_.erase(found);
        }
        release(entry.peer);
        const bool abnormal = status && !status->success();
        if (abnormal) ++metrics_.abnormal;
        if (abnormal && !entry.id.empty()) {
            log(entry.answered ? 3 : 4, entry.id, "request worker ended abnormally", {{"worker_exit", describe_exit(*status)}});
        }
        return true;
    }
#else
    struct Exiting {
        pid_t pid;
        std::string id;
        bool answered;
        std::string peer; // The client whose S-1 slot it holds until it is reaped.
        Clock::time_point kill_at;
        Descriptor pidfd;
        bool watched = false; // The reaper wakes when the pidfd is readable.
        bool killed = false;
    };

    void hand_to_reaper(pid_t pid, Descriptor pidfd, std::string id, bool answered, std::string peer) {
        bool watched = false;
        {
            std::lock_guard lock(reap_mutex_);
#ifdef __linux__
            // The reaper's next wake is then the worker's exit: it need not
            // be woken now to start watching. Added under the lock, so the
            // reaper cannot yet have closed the descriptor.
            if (pidfd.get() >= 0) {
                epoll_event event{};
                event.events = EPOLLIN;
                event.data.fd = pidfd.get();
                watched = ::epoll_ctl(reap_epoll_, EPOLL_CTL_ADD, pidfd.get(), &event) == 0;
            }
#endif
            exiting_.push_back({pid, std::move(id), answered, std::move(peer), Clock::now() + options_.grace,
                                std::move(pidfd), watched});
        }

        if (!watched) wake_reaper();
    }

    void wake_reaper() {
        const char byte = 1;
        (void)!::write(wake_[1], &byte, 1); // A full pipe already wakes it.
    }

    // A descriptor that becomes readable when `pid` exits, or -1 where the
    // system has none (the reaper then looks every 2 ms). It is always
    // close-on-exec.
    static int open_pidfd(pid_t pid) {
#if defined(__linux__) && defined(SYS_pidfd_open)
        const long descriptor = ::syscall(SYS_pidfd_open, pid, 0);
        return descriptor >= 0 ? static_cast<int>(descriptor) : -1;
#else
        (void)pid;
        return -1;
#endif
    }

    // Waits for every finished worker as it exits (on its pidfd), releases
    // the S-1 slot it held, and logs traps and failures. A worker that does
    // not exit within the grace period is killed.
    void reap(std::stop_token stop) {
        std::vector<Exiting> pending;
        // A worker handed over while the reaper sleeps does not wake it, so
        // no sleep is longer than the grace period it must be killed after.
        const auto longest = std::clamp<Clock::duration>(options_.grace, 10ms, 1s);
#ifndef __linux__
        std::vector<pollfd> watched;
#endif
        for (;;) {
            {
                std::lock_guard lock(reap_mutex_);
                for (auto& entry : exiting_) pending.push_back(std::move(entry));
                exiting_.clear();
            }
            const bool stopping = stop.stop_requested();
            if (stopping && pending.empty()) return;
            const auto now = Clock::now();
            std::erase_if(pending, [&](Exiting& entry) {
                if (!finish(entry)) {
                    if (!entry.killed && (stopping || now >= entry.kill_at)) {
                        ::kill(entry.pid, SIGKILL);
                        entry.killed = true;
                    }
                    return false;
                }
                // Removed by hand, not by the close: a descriptor a child
                // of the host still shared would keep the watch.
#ifdef __linux__
                if (entry.watched) (void)::epoll_ctl(reap_epoll_, EPOLL_CTL_DEL, entry.pidfd.get(), nullptr);
#endif
                return true;
            });
            auto next = now + longest;
            bool unwatched = false;
            for (const auto& entry : pending) {
                if (!entry.watched) unwatched = true;
                if (!entry.killed) next = std::min(next, entry.kill_at);
            }
            auto timeout = std::chrono::ceil<std::chrono::milliseconds>(next - Clock::now()).count();
            if (unwatched) timeout = std::min<long long>(timeout, 2);
            const int wait = static_cast<int>(std::max<long long>(0, timeout));
            bool woken = false;
#ifdef __linux__
            epoll_event events[64];
            const int ready = ::epoll_wait(reap_epoll_, events, 64, wait);
            for (int i = 0; i < ready; ++i) woken = woken || events[i].data.fd == wake_[0];
#else
            watched.assign(1, pollfd{wake_[0], POLLIN, 0});
            (void)::poll(watched.data(), watched.size(), wait);
            woken = watched[0].revents != 0;
#endif
            if (woken) {
                char drain[64];
                while (::read(wake_[0], drain, sizeof drain) > 0) {}
            }
        }
    }

    // Reaps the worker if it has exited: true when it is gone.
    bool finish(const Exiting& entry) {
        int status = 0;
        pid_t done = 0;
        {
            // With the pid set locked, kill_all never signals a reaped pid.
            std::lock_guard lock(pids_mutex_);
            do {
                done = ::waitpid(entry.pid, &status, WNOHANG);
            } while (done < 0 && errno == EINTR);
            if (done == 0) return false;
            live_.erase(entry.pid);
        }
        release(entry.peer);
        const bool abnormal = done > 0 && !(WIFEXITED(status) && WEXITSTATUS(status) == 0);
        if (abnormal) ++metrics_.abnormal;
        if (abnormal && !entry.id.empty()) {
            log(entry.answered ? 3 : 4, entry.id, "request worker ended abnormally", {{"worker_exit", describe_exit(status)}});
        }
        return true;
    }
#endif

    HostOptions options_;
    fs::path executable_;
    SqlHost& sql_;
    std::optional<WebBundle> web_;
    // Const, so that a program's configuration may be read where it is
    // (view_config) while the host serves.
    const std::map<std::string, std::string, std::less<>> config_;
    SessionHost sessions_;
    std::vector<std::string> local_hosts_;
    worker::ImageDigest image_digest_{};
    std::uint64_t id_prefix_ = 0;

    // Written by every request, at its start and at its end: together, and
    // apart from what requests only read.
    struct alignas(64) {
        std::atomic<std::uint64_t> sequence{0};
        std::atomic<std::size_t> running{0};
        std::atomic<std::size_t> in_flight{0};
    } shared_;

    alignas(64) std::mutex admission_mutex_;
    std::list<SlotWaiter*> slot_waiters_;
    std::atomic<std::size_t> waiting_{0};
    std::atomic<std::size_t> slow_waiters_{0};
    std::size_t client_workers_ = 1;
    std::map<std::string, std::size_t, std::less<>> held_by_client_;

    std::mutex ready_mutex_;
    std::condition_variable ready_changed_;
    std::deque<Worker> ready_;
    std::size_t warming_ = 0;

#ifdef _WIN32
    // SIGKILL's number: a worker the host ends exits with 128 + 9.
    static constexpr int kill_signal = 9;

    std::mutex pids_mutex_;
    // Every started worker until it is reaped, with its process handle.
    std::map<worker_pid, neura::platform::Process> live_;
    HANDLE job_ = nullptr;
    std::atomic<bool> start_failure_logged_{false};

    std::mutex reap_mutex_;
    std::vector<Exiting> exiting_;
    neura::platform::native_socket wake_[2] = {neura::platform::invalid_socket, neura::platform::invalid_socket};

    std::vector<std::string> worker_arguments_;
    std::vector<std::pair<std::string, std::string>> worker_environment_;
#else
    std::mutex pids_mutex_;
    std::set<pid_t> live_;

    std::mutex reap_mutex_;
    std::vector<Exiting> exiting_;
    int wake_[2] = {-1, -1};
#ifdef __linux__
    int reap_epoll_ = -1; // The reaper's wake pipe and the exiting workers' pidfds.
#endif

    std::vector<std::string> worker_arguments_;
    std::vector<std::pair<std::string, std::string>> worker_environment_;
    std::vector<std::string> worker_environ_text_;
    std::vector<char*> worker_environ_;
    std::mutex zygote_mutex_;
    std::unique_ptr<ZygoteClient> zygote_;
    int zygote_restarts_ = 0;
#endif
    std::atomic<long> refusals_left_{0};

    struct Metrics {
        // Of every request: the responses by status class, then the starts.
        static constexpr std::size_t starts = 5;
        ShardedCounters<starts + 1> often;
        std::atomic<std::uint64_t> rejected{0};
        std::atomic<std::uint64_t> timeouts{0};
        std::atomic<std::uint64_t> resets{0};
        std::atomic<std::uint64_t> abnormal{0};
        std::atomic<std::uint64_t> retried{0};
    };
    Metrics metrics_;
    std::mutex metrics_mutex_;
    worker::MetricTable application_metrics_;
    std::atomic<bool> ready_for_requests_{false};
    std::shared_ptr<neura::nvr::Image> inproc_image_;
    std::size_t inproc_image_bytes_ = 0;
    std::shared_ptr<neura::nvm::TierCache> inproc_tier_cache_;
    std::shared_ptr<neura::nvm::BlockingPool> inproc_fs_pool_;
    std::shared_ptr<neura::nvm::BlockingPool> inproc_dns_pool_;
    std::shared_ptr<neura::nvm::SchedulerMetrics> scheduler_metrics_;
    bool snapshot_init_active_ = false;
    // Leased under an S-1 slot, so there are at most S-1. After the image,
    // tier cache and pools they refer to, so they are destroyed first.
    SlotPool<RunnerSlot> runner_slots_;
#ifdef __linux__
    std::atomic<const http::Reactor*> reactor_{nullptr};
#endif

    std::mutex log_mutex_;
    std::jthread reaper_;
    std::jthread spawner_;
};

// ---------------------------------------------------------------------------
// Signals and the foreground loop

#ifdef _WIN32
// Set from the console handler's thread and from the reload event.
std::atomic<bool> stop_requested{false};
std::atomic<bool> reload_requested{false};

// Console events stand for signals (W10): Ctrl+C and Ctrl+Break drain, as
// SIGINT and SIGTERM do. Closing the console, logoff and shutdown drain too,
// within the time the system gives: it ends a process once the handler of
// such an event returns, so this handler returns only when the drain has
// ended the process (or the system has).
bool drain_on_console_event(neura::platform::ConsoleEvent event) {
    stop_requested = true;
    if (event == neura::platform::ConsoleEvent::ctrl_c || event == neura::platform::ConsoleEvent::ctrl_break) {
        return true;
    }
    for (;;) ::Sleep(INFINITE);
}

void install_signals() {
    neura::platform::on_console_event(drain_on_console_event);
}

// Windows has no SIGHUP: the host rereads its TLS files when its reload
// event is set, which `neura-server-host --reload <pid>` does (W27). The
// event lives in the session's namespace, as a signal reaches only the
// processes its sender may signal.
std::wstring reload_event_name(neura::platform::process_id pid) {
    return L"Local\\neura-server-host-reload-" + std::to_wstring(pid);
}

// This host's reload event (auto-reset), or null with the reason.
HANDLE create_reload_event(std::string& problem) {
    const auto name = reload_event_name(neura::platform::current_process_id());
    const HANDLE event = ::CreateEventW(nullptr, FALSE, FALSE, name.c_str());
    if (event == nullptr) {
        problem = neura::platform::error_message(neura::platform::last_error());
        return nullptr;
    }
    if (::GetLastError() == ERROR_ALREADY_EXISTS) {
        // Another process made the event first and could set it at will.
        ::CloseHandle(event);
        problem = "another process created the event first";
        return nullptr;
    }
    return event;
}

// neura-server-host --reload <pid>: sets the reload event of that host.
int request_reload(std::string_view text) {
    neura::platform::process_id pid = 0;
    const auto [end, error] = std::from_chars(text.data(), text.data() + text.size(), pid);
    if (error != std::errc{} || end != text.data() + text.size() || pid == 0) {
        std::cerr << "neura-server-host: --reload expects the process identifier of a server host\n";
        return 1;
    }
    const HANDLE event = ::OpenEventW(EVENT_MODIFY_STATE, FALSE, reload_event_name(pid).c_str());
    if (event == nullptr) {
        const auto code = neura::platform::last_error();
        if (code == ERROR_FILE_NOT_FOUND) {
            std::cerr << "neura-server-host: no server host with process identifier " << pid
                      << " runs in this session\n";
        } else {
            std::cerr << "neura-server-host: cannot reach the server host " << pid << ": "
                      << neura::platform::error_message(code) << '\n';
        }
        return 1;
    }
    const bool set = ::SetEvent(event) != 0;
    const auto code = neura::platform::last_error();
    ::CloseHandle(event);
    if (!set) {
        std::cerr << "neura-server-host: cannot ask the server host " << pid << " to reload: "
                  << neura::platform::error_message(code) << '\n';
        return 1;
    }
    return 0;
}
#else
// A signal handler sets these on whichever thread takes the signal, and
// another thread reads them. An atomic without a lock is safe in a handler.
std::atomic<int> stop_requested{0};
std::atomic<int> reload_requested{0};
static_assert(std::atomic<int>::is_always_lock_free);

extern "C" void on_signal(int signal) {
    if (signal == SIGHUP) reload_requested.store(1, std::memory_order_relaxed);
    else stop_requested.store(1, std::memory_order_relaxed);
}

void install_signals() {
    struct sigaction action{};
    action.sa_handler = on_signal;
    sigemptyset(&action.sa_mask);
    for (const int signal : {SIGHUP, SIGINT, SIGTERM}) ::sigaction(signal, &action, nullptr);
    struct sigaction ignore{};
    ignore.sa_handler = SIG_IGN;
    ::sigaction(SIGPIPE, &ignore, nullptr);
}
#endif

struct Active {
    std::jthread thread;
    std::shared_ptr<std::atomic<bool>> finished;
};

// How long an accept loop waits after a failed accept before it tries again.
constexpr auto accept_backoff = 100ms;

// A failure that can repeat many times a second (an accept without
// descriptors): logged at once, then at most once every ten seconds with the
// number of repeats in between.
class RepeatedProblem {
public:
    template <typename Logger>
    void note(Logger& host, const std::string& message) {
        const auto now = Clock::now();
        if (logged_ && now - last_ < 10s) {
            ++repeats_;
            return;
        }
        neura::nvm::HeaderPairs fields;
        if (repeats_ > 0) fields.emplace_back("repeated", std::to_string(repeats_));
        host.log(4, {}, message, fields);
        logged_ = true;
        last_ = now;
        repeats_ = 0;
    }

private:
    bool logged_ = false;
    Clock::time_point last_{};
    std::uint64_t repeats_ = 0;
};

// Serves the admin listener on its own thread until the drain ends the
// process: one short connection thread each, outside worker admission. Those
// threads share `answers_` with the listener, so it lives as long as any of
// them, and reach the host only through it, under its mutex.
class AdminListener {
public:
    AdminListener(std::span<const http::ListenEndpoint> endpoints, Host& host) : answers_(std::make_shared<Answers>()) {
        answers_->host = &host;
        http::ListenerLimits limits;
        limits.connections = 16;
        limits.http.request_timeout = 5s;
        limits.http.head_timeout = 5s;
        listeners_.emplace(endpoints, limits);
        // A connection from a loopback peer is answered only for a loopback
        // Host name with an admin port, as --local-hosts does: a page on
        // another name that resolves to the loopback address (DNS
        // rebinding) cannot read /metrics. A connection from another
        // address, such as a health check by IP, is not restricted.
        for (const auto& endpoint : listeners_->endpoints()) {
            const auto port = ":" + std::to_string(endpoint.port);
            for (const char* name : {"127.0.0.1", "localhost", "[::1]"}) answers_->local_hosts.push_back(name + port);
        }
        thread_ = std::jthread([this](std::stop_token stop) { run(stop); });
    }

    // Waits for an answer being made. The host outlives the listener, and with
    // it every use of the host here.
    ~AdminListener() {
        std::lock_guard lock(answers_->mutex);
        answers_->host = nullptr;
    }

    std::span<const http::BoundEndpoint> endpoints() const { return listeners_->endpoints(); }

private:
    struct Answers {
        std::mutex mutex;
        Host* host = nullptr; // Under the mutex; null once the listener has ended.
        std::vector<std::string> local_hosts; // Written before the first connection.
    };

    void run(std::stop_token stop) {
        while (!stop.stop_requested()) {
            http::AcceptResult accepted;
            try {
                accepted = listeners_->accept_until(http::ConnectionClock::now() + 200ms);
            } catch (const std::exception&) {
                // A listener that keeps failing would otherwise spin.
                std::this_thread::sleep_for(accept_backoff);
                continue;
            }
            if (accepted.status == http::AcceptStatus::Exhausted) std::this_thread::sleep_for(accept_backoff);
            if (accepted.status != http::AcceptStatus::Accepted) continue;
            const bool local = loopback(accepted.connection->peer_address());
            neura::util::start_detached([local, answers = answers_, connection = std::move(*accepted.connection)]() mutable {
                const http::BufferedResponder respond = [&answers, local](const http::RequestHead& head, std::string_view) {
                    if (local && !allowed(head, answers->local_hosts)) {
                        http::BufferedResponse response;
                        response.status = 421;
                        response.headers.push_back({"Content-Type", "text/plain; charset=utf-8"});
                        response.headers.push_back({"Cache-Control", "no-store"});
                        response.body = "misdirected\n";
                        return response;
                    }
                    std::lock_guard lock(answers->mutex);
                    if (answers->host != nullptr) return answers->host->admin(head);
                    http::BufferedResponse response;
                    response.status = 503;
                    response.headers.push_back({"Content-Type", "text/plain; charset=utf-8"});
                    response.headers.push_back({"Cache-Control", "no-store"});
                    response.body = "stopping\n";
                    return response;
                };
                try {
                    (void)std::move(connection).serve(respond);
                } catch (const std::exception&) {
                }
            });
        }
    }

    static bool loopback(std::string_view address) {
        return address.starts_with("127.") || address == "::1" || address.starts_with("::ffff:127.");
    }

    static bool allowed(const http::RequestHead& head, const std::vector<std::string>& local_hosts) {
        const http::Header* host = nullptr;
        std::size_t hosts = 0;
        for (const auto& header : head.headers) {
            if (header.name != "host") continue;
            host = &header;
            ++hosts;
        }
        if (hosts != 1) return false;
        auto value = host->value;
        for (auto& c : value) if (c >= 'A' && c <= 'Z') c = static_cast<char>(c - 'A' + 'a');
        return std::ranges::find(local_hosts, value) != local_hosts.end();
    }

    const std::shared_ptr<Answers> answers_;
    std::optional<http::ListenerSet> listeners_;
    std::jthread thread_;
};

#ifndef _WIN32
// The descriptors the limits can take at once, roughly: per connection its
// socket and an HTTP/2 connection's wake pipe; per S-1 slot and ready worker
// its channel (and a pidfd while it exits); and the host's own (listeners,
// the zygote, pools, logs). Raises the soft RLIMIT_NOFILE toward that, up to
// the hard limit, and says clearly when the limit stays below it: past it,
// accepted connections are closed at once.
void check_descriptor_limit(const HostOptions& options, Host& host) {
    const std::uint64_t needed = std::uint64_t{options.limits.connections} * 3 +
                                 (std::uint64_t{options.max_workers} + options.ready_workers) * 3 +
                                 options.endpoints.size() + options.admin_endpoints.size() + 64;
    rlimit limit{};
    if (::getrlimit(RLIMIT_NOFILE, &limit) != 0 || limit.rlim_cur == RLIM_INFINITY || limit.rlim_cur >= needed) return;
    rlimit raised = limit;
    raised.rlim_cur = limit.rlim_max == RLIM_INFINITY || limit.rlim_max > needed ? static_cast<rlim_t>(needed) : limit.rlim_max;
    if (raised.rlim_cur > limit.rlim_cur && ::setrlimit(RLIMIT_NOFILE, &raised) == 0) limit = raised;
    if (limit.rlim_cur >= needed) return;
    host.log(3, {},
             "the descriptor limit (RLIMIT_NOFILE, " + std::to_string(limit.rlim_cur) + ") is below the about " +
                 std::to_string(needed) + " that --max-connections " + std::to_string(options.limits.connections) +
                 " and --max-workers " + std::to_string(options.max_workers) +
                 " can use; past it, new connections are closed at once. Raise the limit (ulimit -n) or lower "
                 "--max-connections",
             {{"limit", std::to_string(limit.rlim_cur)}, {"needed", std::to_string(needed)}});
}
#endif

void print_endpoint(std::string_view what, const http::BoundEndpoint& endpoint) {
    const bool v6 = endpoint.address.find(':') != std::string::npos;
    std::cout << "neura-server-host: " << what << ' ' << (endpoint.tls ? "https" : "http") << "://" << (v6 ? "[" : "")
              << endpoint.address << (v6 ? "]" : "") << ':' << endpoint.port << '\n';
}

#ifdef __linux__
constexpr std::string_view prepared_app_option = "--experimental-prepared-app";

struct PreparedAppOptions {
    worker::ImageDigest pin{};
    fs::path image;
    http::ListenEndpoint endpoint;
    http::ListenerLimits limits;
    std::uint32_t max_in_flight = 3;
    std::chrono::seconds drain_timeout{3};
};

PreparedAppOptions prepared_app_options(int argc, char** argv) {
    PreparedAppOptions preview;
    const auto digest = argc > 2 ? neura::project::Sha256Digest::parse(argv[2]) : std::nullopt;
    if (!digest) throw std::invalid_argument("experimental prepared App requires a reviewed SHA-256 image pin");
    const auto hex = digest->hex();
    for (std::size_t i = 0; i < preview.pin.size(); ++i) {
        unsigned byte;
        const auto [end, error] = std::from_chars(hex.data() + 2 * i, hex.data() + 2 * i + 2, byte, 16);
        if (error != std::errc{} || end != hex.data() + 2 * i + 2)
            throw std::invalid_argument("experimental prepared App image pin is invalid");
        preview.pin[i] = static_cast<std::uint8_t>(byte);
    }
    preview.limits.connections = 32;
    preview.limits.http.http2.tls = false;
    preview.limits.http.http2.cleartext = false;
    preview.limits.http.request_timeout = 2s;
    preview.limits.http.head_timeout = 2s;
    preview.limits.http.body_idle_timeout = 1s;
    preview.limits.http.request.body_bytes = 0;
    preview.limits.http.response_bytes = 512;
    std::set<std::string_view> seen;
    for (int i = 3; i < argc; ++i) {
        const std::string_view arg = argv[i];
        if (!arg.starts_with('-')) {
            if (!preview.image.empty() || arg.empty())
                throw std::invalid_argument("experimental prepared App expects one image");
            preview.image = argv[i];
            continue;
        }
        if (!seen.insert(arg).second)
            throw std::invalid_argument("experimental prepared App option repeated: " + std::string(arg));
        const auto value = [&] {
            if (++i >= argc) throw std::invalid_argument("missing experimental prepared App value for " + std::string(arg));
            return std::string_view(argv[i]);
        };
        if (arg == "--listen") preview.endpoint = parse_endpoint(arg, value());
        else if (arg == "--max-in-flight") preview.max_in_flight = static_cast<std::uint32_t>(parse_count(arg, value(), 1, 3));
        else if (arg == "--max-connections") preview.limits.connections = parse_count(arg, value(), 1, 128);
        else if (arg == "--request-timeout") preview.limits.http.request_timeout = std::chrono::seconds(parse_count(arg, value(), 1, 5));
        else if (arg == "--drain-timeout") preview.drain_timeout = std::chrono::seconds(parse_count(arg, value(), 0, 5));
        else throw std::invalid_argument("unsupported experimental prepared App option: " + std::string(arg));
    }
    if (preview.image.empty() || preview.endpoint.address != "127.0.0.1")
        throw std::invalid_argument("experimental prepared App requires one explicit 127.0.0.1 listener and an image");
    return preview;
}

bool equals_prepared_token(std::string_view value, std::string_view expected) {
    return std::ranges::equal(value, expected, [](char a, char b) {
        return (a >= 'A' && a <= 'Z' ? a + ('a' - 'A') : a) == b;
    });
}

int serve_prepared_app(PreparedAppOptions options) {
    install_signals();
    confinement::protect_host();
    // The kernel resolves this to the executable already mapped by this
    // launching process, not argv[0] or a replaceable installation path.
    worker::PreparedMuxSupervisor runtime("/proc/self/exe", options.image, options.pin,
                                           {.mailbox_slots = options.max_in_flight});
    const auto admission = runtime.mailbox(); // Sole request/client credit; only one client address is supported.
    options.limits.http.draining = &draining;
    std::optional<http::ListenerSet> listeners;
    listeners.emplace(std::span(&options.endpoint, 1), options.limits);
    const auto endpoint = listeners->endpoints().front();
    const auto authority = "127.0.0.1:" + std::to_string(endpoint.port);
    const auto local = "localhost:" + std::to_string(endpoint.port);
    std::stop_source close_connections;
    const auto id_prefix = request_id_prefix();
    // Like v1, reserve the first ordinal for startup. Requests keep the
    // same host prefix across replacements of the confined process.
    std::atomic<std::uint64_t> id{1};
    std::vector<Active> active;
    struct CloseIdle {
        std::stop_source& connections;
        ~CloseIdle() { connections.request_stop(); }
    } close_idle{close_connections};
    print_endpoint("listening on", endpoint);
    std::cout << "neura-server-host: experimental prepared App ready" << std::endl;

    while (!stop_requested.load(std::memory_order_relaxed) && runtime.status().accepting) {
        std::erase_if(active, [](const Active& entry) { return entry.finished->load(); });
        auto result = listeners->accept_until(Clock::now() + 50ms);
        if (result.status == http::AcceptStatus::Exhausted) std::this_thread::sleep_for(accept_backoff);
        if (result.status != http::AcceptStatus::Accepted) continue;
        auto connection = std::move(*result.connection);
        if (connection.peer_address() != "127.0.0.1") continue;
        auto done = std::make_shared<std::atomic<bool>>(false);
        const auto quit = close_connections.get_token();
        active.push_back({std::jthread([&, done, quit, connection = std::move(connection)]() mutable {
            try {
                const http::ObservedTcpResponder respond =
                    [&](const http::RequestHead& head, http::RequestBody&, http::ResponseWriter& writer,
                        http::ConnectionClock::time_point deadline, const http::TcpFailureProbe& failed) {
                    const auto single = [&](const auto& predicate) {
                        return std::ranges::count_if(head.headers, predicate) == 1;
                    };
                    const auto allowed_host = [&](const auto& field) {
                        return field.name == "host" &&
                               (field.value == authority || equals_prepared_token(field.value, local));
                    };
                    const bool host_ok = single([](const auto& field) { return field.name == "host"; }) &&
                                         single(allowed_host);
                    if (!host_ok) {
                        if (writer.start(421, {}, 0) == http::StreamStatus::Ready) (void)writer.finish();
                        return;
                    }
                    neura::nvm::ServerRequest request;
                    request.request_id = format_request_id(id_prefix, id.fetch_add(1, std::memory_order_relaxed) + 1);
                    request.peer = "127.0.0.1";
                    request.method = head.method;
                    request.target = head.target;
                    request.scheme = "http";
                    // Application-facing legacy metadata; the physical
                    // grant uses the original monotonic deadline instead.
                    const auto left = std::chrono::duration_cast<std::chrono::nanoseconds>(
                        deadline - http::host_deadline_margin - Clock::now()).count();
                    request.deadline = std::chrono::duration_cast<std::chrono::nanoseconds>(
                        std::chrono::system_clock::now().time_since_epoch()).count() + left;
                    for (const auto& [name, value] : head.headers) {
                        // Retain no hop options other than the HTTP parser's
                        // verified close/keep-alive connection policy.
                        if (name == "connection" &&
                            (equals_prepared_token(value, "close") || equals_prepared_token(value, "keep-alive"))) continue;
                        request.headers.emplace_back(name, value);
                    }
                    serve_bodyless_mailbox(admission, std::move(request), head, writer, deadline, failed);
                };
                (void)std::move(connection).serve_observed(respond, quit);
            } catch (...) {}
            done->store(true);
        }), done});
    }

    const bool healthy = runtime.status().accepting;
    const auto deadline = Clock::now() + options.drain_timeout;
    runtime.begin_drain(deadline);
    draining.store(true);
    listeners.reset();
    runtime.join(); // Physical request credits retire only after acknowledgement or reaping.
    while (admission->active() && Clock::now() < deadline) std::this_thread::sleep_for(1ms);
    close_connections.request_stop(); // Unblocks idle TCP I/O without exposing descriptors to the worker.
    active.clear();
    return healthy ? 0 : 1;
}
#endif

int serve(HostOptions options, const char* argv0) {
    install_signals();
    confinement::protect_host();
    // Resolve host-only settings here so a worker never receives an auth
    // credential through its environment or an application config lookup.
    if (options.env_prefix) {
        for (const auto& [name, value] : neura::platform::environment()) {
#ifdef _WIN32
            // Windows environment names are case-insensitive. Never pass
            // through a differently cased spelling of a reserved setting.
            const auto lower = [](std::string text) {
                for (auto& c : text) if (c >= 'A' && c <= 'Z') c = static_cast<char>(c + 'a' - 'A');
                return text;
            };
            if (!lower(name).starts_with(lower(*options.env_prefix))) continue;
            auto key = name.substr(options.env_prefix->size());
            const auto folded = lower(key);
            // `origin` too: the host's Host check and a worker's Origin
            // check must read the same value.
            if (!folded.starts_with("auth.") && !folded.starts_with("sessions.") && folded != "origin") continue;
            if (folded.starts_with("auth.") && key.rfind('.') > 4) {
                // Keep the case-sensitive policy name, fold only the
                // reserved prefix and the setting name.
                key = "auth." + key.substr(5, key.rfind('.') - 5) + folded.substr(key.rfind('.'));
            } else key = folded;
#else
            if (!name.starts_with(*options.env_prefix)) continue;
            const auto key = name.substr(options.env_prefix->size());
            // `origin` too: the host's Host check and a worker's Origin
            // check must read the same value.
            if (!key.starts_with("auth.") && !key.starts_with("sessions.") && key != "origin") continue;
#endif
            options.secret_env.insert(name);
            options.config[key] = value;
        }
    }
    // The variables that hold the pools' passwords, before SqlHost takes the
    // sql.* keys out of the configuration.
    // Every pool that is not SQLite is PostgreSQL (a URL or a libpq
    // key=value string), whose libpq reads PG* variables.
    for (const auto& [key, value] : options.config) {
        if (!key.starts_with("sql.")) continue;
        if (key.ends_with(".password_env")) options.secret_env.insert(value);
        if (key.ends_with(".url") && !value.starts_with("sqlite:")) options.postgres = true;
    }
    for (const auto& pool : options.sql_pools) {
        const auto equals = pool.find('=');
        if (equals == std::string::npos || !std::string_view(pool).substr(equals + 1).starts_with("sqlite:")) {
            options.postgres = true;
        }
    }
    options.holds_secrets = options.certificate.has_value() || !options.sql_pools.empty() ||
                            std::any_of(options.config.begin(), options.config.end(),
                                        [](const auto& entry) {
                                            return entry.first.starts_with("sql.") || entry.first.starts_with("auth.") ||
                                                   entry.first.starts_with("sessions.");
                                        });
    if (options.holds_secrets) confinement::disable_core_files();
    // `origin` (the deployment's own origins) defaults to sessions.origin.
    // Both are checked, with every sessions.* setting, before SQL pools open
    // or migrations apply: a typo fails the start and changes nothing.
    (void)SessionHost(options.config, options.config_base, false);
    // The cookies a worker treats as credentials in log records, beyond the
    // host's own (credential_headers.hpp). A worker reads the setting as
    // Context.config does: the prefixed environment variable first.
    {
        std::optional<std::string> listed;
        if (options.env_prefix) {
#ifdef _WIN32
            std::error_code error;
            listed = neura::platform::get_env(*options.env_prefix + "log.credential_cookies", error);
#else
            if (const char* text = std::getenv((*options.env_prefix + "log.credential_cookies").c_str())) listed = text;
#endif
        }
        if (const auto found = options.config.find("log.credential_cookies"); !listed && found != options.config.end())
            listed = found->second;
        if (listed && !neura::nvm::CredentialHeaders::cookie_names(*listed))
            throw std::runtime_error("log.credential_cookies must list cookie names separated by commas");
    }
    if (const auto found = options.config.find("sessions.origin");
        found != options.config.end() && !options.config.contains("origin"))
        options.config["origin"] = found->second;
    // Refuse an invalid page before opening SQL pools or applying migrations.
    const auto executable = host_executable(argv0);
    std::optional<WebBundle> web;
    if (options.web_bundle)
        web.emplace(*options.web_bundle, options.web_digest, options.web_dev, options.web_render,
                    options.max_steps.value_or(10'000'000), executable);
    // SQL pools and migrations, before any worker exists.
    SqlHost sql(options.sql_pools, options.config, options.config_base);
    {
        std::vector<std::string> messages;
        const auto problem = sql.prepare(options.migrate_only, messages);
        for (const auto& message : messages) std::cerr << json_log_line(2, {}, message, {}) << std::flush;
        if (problem) {
            std::cerr << "neura-server-host: " << *problem << '\n';
            return 1;
        }
    }
    if (options.migrate_only) {
        std::cout << "neura-server-host: migrations are up to date" << std::endl;
        return 0;
    }
    if (sql.enabled()) options.capabilities.sql = true;
    auto host = std::make_unique<Host>(options, executable, sql, std::move(web));
#ifndef _WIN32
    check_descriptor_limit(options, *host);
#endif
#ifdef _WIN32
    std::string reload_problem;
    const HANDLE reload_event = create_reload_event(reload_problem);
    if (reload_event == nullptr) {
        host->log(3, {}, "no reload event; --reload cannot reach this host", {{"reason", reload_problem}});
    }
#endif
    // The admin listener answers /livez, and /readyz with 503, while the
    // startup check runs.
    std::unique_ptr<AdminListener> admin;
    if (!options.admin_endpoints.empty()) {
        try {
            admin = std::make_unique<AdminListener>(options.admin_endpoints, *host);
        } catch (const std::exception& error) {
            std::cerr << "neura-server-host: admin listener: " << error.what() << '\n';
            return 1;
        }
        for (const auto& endpoint : admin->endpoints()) print_endpoint("admin on", endpoint);
        std::cout.flush();
    }
    if (options.startup_check && !host->check_startup()) {
        std::cerr << "neura-server-host: the startup check failed; not listening\n";
        return 1;
    }
    std::optional<http::ListenerSet> listeners;
    Host* counted = host.get();
    options.limits.http.response_finished = [counted] { counted->response_written(); };
    options.limits.http.draining = &draining;
    try {
        listeners.emplace(options.endpoints, options.limits);
    } catch (const std::exception& error) {
        std::cerr << "neura-server-host: " << error.what() << '\n';
        return 1;
    }
    if (options.local_hosts) host->allow_local_hosts(listeners->endpoints());
#ifdef __linux__
    std::optional<http::Reactor> reactor; // After the host, which its requests use.
    if (options.executors > 0) {
        // More loops than S-1 slots could only wait for one.
        http::Reactor::Options loops;
        loops.executors = std::min(options.executors, options.max_workers);
        loops.admission = counted;
        loops.request_stacks = options.postgres || host->runs_tasks_on_loops();
        reactor.emplace(loops,
                        [counted](const http::RequestHead& head, http::RequestBody& body, http::ResponseWriter& writer,
                                  http::ConnectionClock::time_point deadline, const std::string& peer,
                                  http::Admission::Verdict verdict) {
                            counted->handle_received(head, body, writer, deadline, peer, false, verdict);
                        });
        host->count_reactor(*reactor);
    }
#endif
    host->mark_ready();
    for (const auto& endpoint : listeners->endpoints()) print_endpoint("listening on", endpoint);
    std::cout << "neura-server-host: ready" << std::endl;

    std::vector<Active> active;
    RepeatedProblem accept_problems;
    while (!stop_requested.load(std::memory_order_relaxed)) {
#ifdef _WIN32
        if (reload_event != nullptr && ::WaitForSingleObject(reload_event, 0) == WAIT_OBJECT_0) reload_requested = true;
#endif
        if (reload_requested.load(std::memory_order_relaxed)) {
            reload_requested.store(0, std::memory_order_relaxed);
            try {
                listeners->reload_tls();
                host->log(2, {}, "reloaded the TLS certificate and key");
            } catch (const std::exception& error) {
                host->log(4, {}, std::string("TLS reload failed; keeping the previous files: ") + error.what());
            }
        }
        std::erase_if(active, [](Active& entry) { return entry.finished->load(); });
        http::AcceptResult accepted;
        try {
            accepted = listeners->accept_until(http::ConnectionClock::now() + 200ms);
        } catch (const std::exception& error) {
            accept_problems.note(*host, std::string("accept failed: ") + error.what());
            std::this_thread::sleep_for(accept_backoff);
            continue;
        }
        if (accepted.status == http::AcceptStatus::Exhausted) {
            // Out of descriptors: the connection was closed at once, and
            // the loop waits before it accepts again, logging once a period.
            accept_problems.note(*host, "accept failed: out of descriptors or socket memory; connections are "
                                        "closed until descriptors are free (see the descriptor limit)");
            std::this_thread::sleep_for(accept_backoff);
            continue;
        }
        if (accepted.status != http::AcceptStatus::Accepted) continue;
        auto connection = std::move(*accepted.connection);
#ifdef __linux__
        if (reactor && connection.plain_http1()) {
            reactor->adopt(std::move(connection));
            continue;
        }
#endif
        auto finished = std::make_shared<std::atomic<bool>>(false);
        Host* raw = host.get();
        std::string peer(connection.peer_address());
        const bool secure = connection.secure();
        // A thread that the system refuses (its limit on threads, or memory)
        // costs this connection, which closes as the unstarted thread's
        // function is destroyed, and not the host.
        try {
            active.push_back({std::jthread([raw, finished, peer, secure, connection = std::move(connection)]() mutable {
                                  const http::Responder respond =
                                      [raw, &peer, secure](const http::RequestHead& head, http::RequestBody& body,
                                                           http::ResponseWriter& writer,
                                                           http::ConnectionClock::time_point deadline) {
                                          raw->handle(head, body, writer, deadline, peer, secure);
                                      };
                                  try {
                                      (void)std::move(connection).serve(respond);
                                  } catch (const std::exception&) {
                                  }
                                  finished->store(true);
                              }),
                              finished});
        } catch (const std::system_error& error) {
            accept_problems.note(*host, std::string("a connection was closed: no thread could be started to serve "
                                                    "it: ") + error.what());
            std::this_thread::sleep_for(accept_backoff);
        }
    }

    // Drain: stop accepting, answer 503 to new requests, and wait up to S-12
    // until every request in flight has been answered and its response
    // written. Idle keep-alive connections are not waited for. A worker
    // still runs after it has sent its response: the rest of the image, and
    // with --record-dir the writing of its trace. Within the same deadline
    // the drain also waits until every such worker has been reaped (the
    // reaper still kills one that outlives its grace period); killing it
    // here would lose its trace.
    host->begin_drain();
    listeners.reset();
    host->log(2, {}, "draining");
    const auto drain_deadline = Clock::now() + options.drain_timeout;
    while ((host->in_flight() > 0 || host->slots_held() > 0) && Clock::now() < drain_deadline) {
        std::this_thread::sleep_for(10ms);
    }
    const auto left = host->in_flight();
    if (left > 0) {
        host->log(4, {}, "drain timed out; killing the remaining workers", {{"in_flight", std::to_string(left)}});
    } else if (const auto exiting = host->slots_held(); exiting > 0) {
        host->log(3, {}, "drain timed out; killing workers that answered but have not exited",
                  {{"workers", std::to_string(exiting)}});
    }
    host->kill_all();
    host->log(2, {}, "stopped");
    host->write_native_exits();
    std::cout.flush();
    std::cerr.flush();
    // Idle connection threads are not joined; the process ends here.
    std::_Exit(left > 0 ? 1 : 0);
}

// The options of --worker and --zygote, which the host writes.
WorkerOptions read_worker_options(int argc, char** argv) {
    WorkerOptions options;
    for (int i = 2; i < argc; ++i) {
        const std::string_view arg = argv[i];
        if (arg == "--allow-fs") {
            options.capabilities.fs = true;
        } else if (arg.starts_with("--allow-fs=")) {
            options.capabilities.fs = true;
            std::stringstream stream{std::string(arg.substr(11))};
            std::string prefix;
            while (std::getline(stream, prefix, ',')) {
                if (!prefix.empty()) options.capabilities.fs_prefixes.push_back(prefix);
            }
        } else if (arg == "--allow-net") {
            options.capabilities.net = true;
        } else if (neura::cli::parse_http_client_option(arg, options.capabilities)) {
            continue;
        } else if (arg == "--allow-env") {
            options.capabilities.env = true;
        } else if (arg == "--allow-sql") {
            options.capabilities.sql = true;
        } else if (arg.starts_with("--record-dir=")) {
#ifdef _WIN32
            options.record_directory = neura::platform::path_from_utf8(arg.substr(13));
#else
            options.record_directory = std::string(arg.substr(13));
#endif
        } else if (arg.starts_with("--max-response-bytes=")) {
            options.response_bytes = std::stoull(std::string(arg.substr(21)));
        } else if (arg.starts_with("--max-steps=")) {
            options.max_steps = std::stoull(std::string(arg.substr(12)));
        } else if (arg.starts_with("--scheduler=")) {
            if (const auto parsed = neura::nvm::parse_scheduler_mode(arg.substr(12))) {
                options.scheduler_mode = *parsed;
            }
        } else if (arg.starts_with("--scheduler-workers=")) {
            options.scheduler_workers = std::stoull(std::string(arg.substr(20)));
        } else if (arg.starts_with("--tier=")) {
            options.tier = static_cast<std::uint8_t>(std::stoul(std::string(arg.substr(7))));
        } else if (arg.starts_with("--jit=")) {
            options.jit = std::string(arg.substr(6));
        } else if (arg == "--test-refuse-assign") {
            options.refuse_assign = true;
        } else if (arg == "--no-core") {
            options.no_core = true;
        } else if (arg == "--reuse") {
            options.reuse = true;
#ifdef _WIN32
        } else if (arg.starts_with("--channel=")) {
            // The inherited socket of the worker's channel, by its value.
            const auto value = arg.substr(10);
            neura::platform::native_socket channel = neura::platform::invalid_socket;
            const auto [end, error] = std::from_chars(value.data(), value.data() + value.size(), channel);
            if (error == std::errc{} && end == value.data() + value.size()) options.channel = channel;
        } else {
            options.image = neura::platform::path_from_utf8(arg);
        }
#else
        } else {
            options.image = arg;
        }
#endif
    }
#ifdef _WIN32
    // A worker leaves console events to the host: it ends when its channel
    // does. It runs in a process group of its own, so the host's Ctrl+Break
    // does not reach it, and it ignores the events the console sends to all.
    neura::platform::ignore_console_events();
#else
    // A worker leaves signals to the host: it ends when its channel does.
    // A zygote's workers inherit this.
    ::signal(SIGINT, SIG_IGN);
    ::signal(SIGPIPE, SIG_IGN);
#endif
    return options;
}

#ifdef _WIN32
// Until the host's drain or a worker's ignoring handler replaces it: the
// statuses a POSIX shell reports for the signals the events stand for (W10).
bool end_on_console_event(neura::platform::ConsoleEvent event) {
    switch (event) {
    case neura::platform::ConsoleEvent::ctrl_c: std::_Exit(130);
    case neura::platform::ConsoleEvent::ctrl_break: std::_Exit(131);
    default: std::_Exit(129);
    }
}

// What every Neura tool sets up first on Windows (tool::start, W10 and
// W17), for the host and its workers alike: no error dialogs, binary
// standard streams (the JSON log lines and the image's output keep their LF),
// UTF-8 console output, DLLs from the system directories only, and the
// default console handler. False on a Windows older than 10 version 2004
// (W03).
bool prepare_windows_process() {
    neura::platform::set_unattended_error_mode();
    neura::platform::set_binary_stdio();
    neura::platform::install_console_streams();
    ::SetDefaultDllDirectories(LOAD_LIBRARY_SEARCH_DEFAULT_DIRS);
    neura::platform::on_console_event(end_on_console_event);
    using GetVersion = LONG(WINAPI*)(OSVERSIONINFOW*);
    const HMODULE ntdll = ::GetModuleHandleW(L"ntdll.dll");
    const auto symbol = ntdll ? reinterpret_cast<void (*)()>(::GetProcAddress(ntdll, "RtlGetVersion")) : nullptr;
    const auto get_version = reinterpret_cast<GetVersion>(symbol);
    if (get_version == nullptr) return true;
    OSVERSIONINFOW info{};
    info.dwOSVersionInfoSize = sizeof info;
    if (get_version(&info) != 0) return true;
    return info.dwMajorVersion > 10 || (info.dwMajorVersion == 10 && info.dwBuildNumber >= 19041);
}
#endif

} // namespace

int main(int argc, char** argv) {
    // The host, its zygote and its request workers (docs/runtime/NVM.md,
    // "Host memory"); a worker's run installs it too (runner::run).
    neura::platform::end_process_when_host_memory_runs_out();
#ifdef _WIN32
    if (!prepare_windows_process()) {
        std::cerr << "neura: Neura needs Windows 10 version 2004 or later\n";
        return 1;
    }
#endif
    try {
#ifdef _WIN32
        if (argc >= 2 && std::string_view(argv[1]) == "--reload") return request_reload(argc == 3 ? argv[2] : "");
        if (argc >= 2 && std::string_view(argv[1]).starts_with("--reload=")) {
            return request_reload(argc == 2 ? std::string_view(argv[1]).substr(9) : "");
        }
#endif
#ifdef __linux__
        if (argc >= 2 && std::string_view(argv[1]) == worker::PreparedMuxProcess::command)
            return worker::run_prepared_mux_worker(argc, argv);
#endif
        if (argc >= 2 && std::string_view(argv[1]) == "--render-worker") {
            confinement::confine_worker(true);
            return run_render_worker(argc, argv);
        }
        if (argc >= 2 && std::string_view(argv[1]) == "--worker") {
            const auto worker = read_worker_options(argc, argv);
            confinement::confine_worker(worker.no_core);
            return run_request_worker(worker);
        }
        if (argc >= 2 && std::string_view(argv[1]) == "--zygote") {
            // The workers it forks keep what it sets here.
            auto worker = read_worker_options(argc, argv);
#ifndef _WIN32
            // Its forked workers may serve malloc from a region of their own.
            worker.activate_arena = &activate_worker_arena;
            worker.arena_used = &worker_arena_used;
#endif
            confinement::confine_worker(worker.no_core);
            return run_worker_zygote(worker);
        }
        // A core tool (docs/design/Products030.md): `--version` alone prints
        // the version line of `neura`, and a host started from an installed
        // generation holds that generation's lease while it serves.
        if (argc == 2 && std::string_view(argv[1]) == "--version") {
            std::cout << neura::tool::version_line() << '\n';
            return 0;
        }
#ifdef __linux__
        const bool prepared = argc >= 2 && std::string_view(argv[1]) == prepared_app_option;
        auto preview = prepared ? std::optional(prepared_app_options(argc, argv)) : std::nullopt;
        auto options = prepared ? HostOptions{} : read_options(argc, argv);
#else
        auto options = read_options(argc, argv);
#endif
        bool removed = false;
        const auto self = neura::tool::executable_path(argv[0]);
#ifdef _WIN32
        // The handle stays open (not inherited) until the host exits.
        [[maybe_unused]] const auto lease = neura::tool::take_lease(self, removed);
#else
        // The descriptor stays open (close-on-exec) until the host exits.
        [[maybe_unused]] const int lease = neura::tool::take_lease(self.c_str(), removed);
#endif
        if (removed) {
            std::cerr << neura::tool::removed_generation_message;
            return 1;
        }
#ifdef __linux__
        if (preview) return serve_prepared_app(std::move(*preview));
#endif
        return serve(std::move(options), argv[0]);
    } catch (const std::bad_array_new_length& error) {
        // A size the runtime should have refused first: a bug, status 70
        // (docs/runtime/NVM.md, "Host memory").
        neura::platform::exit_on_internal_error(error.what());
    } catch (const std::bad_alloc&) {
        neura::platform::exit_out_of_host_memory();
    } catch (const std::length_error& error) {
        neura::platform::exit_on_internal_error(error.what());
    } catch (const std::exception& error) {
        std::cerr << "neura-server-host: " << error.what() << '\n';
        return 1;
    }
}
