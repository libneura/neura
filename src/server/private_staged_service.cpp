// Build-tree-only trusted, pinned, Linux HTTP/1 application runner.
#include "server/connection_lifecycle.hpp"
#include "server/http_listener.hpp"
#include "server/prepared_scoped_stream.hpp"
#include "server/process_confinement.hpp"
#include "server/scoped_stream_wire.hpp"

#include <cerrno>
#include <charconv>
#include <csignal>
#include <dirent.h>
#include <unistd.h>
#include <iostream>
#include <thread>

namespace {
using namespace std::chrono_literals;
using namespace neura::server;
using Service = RecoverableScopedDuplex;
using Clock = Service::Clock;

constexpr std::string_view option = "--trusted-staged-v3";
using Lifecycle=Service::Lifecycle;
constexpr auto max_connections=Lifecycle::connections;
constexpr std::size_t max_status=8;
using HostAdmission=Lifecycle::Admission;
static_assert(Lifecycle::requests==scoped_stream_wire::lanes);
constexpr auto minimum_canary = 35s, maximum_canary = 60s;
constexpr std::uint64_t canary_credit = 33'792;
constexpr auto canary_max_attempts =
    (canary_credit - scoped_stream_wire::escrow_service_reserve) / ScopedStreamProfileV2::request_steps;
static_assert(canary_max_attempts == 8 && canary_credit <= neura::nvm::Execution::max_scoped_app_credit);
constexpr std::uint64_t min_step_reserve = 16'384;
using Headroom = Service::Worker::ExecutionHeadroom;
static_assert(std::atomic<bool>::is_always_lock_free);
std::atomic<bool> stopping{false}, inspect{false};

void on_signal(int signal) noexcept {
    (signal == SIGUSR1 ? inspect : stopping).store(true, std::memory_order_relaxed);
}
void setup_signals() {
    struct sigaction action{};
    action.sa_handler = on_signal;
    if (::sigemptyset(&action.sa_mask)) throw std::runtime_error("cannot initialize private runner signals");
    for (const int signal : {SIGINT, SIGTERM, SIGUSR1})
        if (::sigaction(signal, &action, nullptr)) throw std::runtime_error("cannot install private runner signals");
    // SIGCHLD is deliberately untouched: PreparedMuxProcess owns its reap.
}

struct Options {
    std::filesystem::path image;
    std::string_view manifest;
    std::uint16_t port;
    std::optional<std::uint64_t> drain_at_steps{};
    std::optional<std::chrono::seconds> canary{};
};

// Lifetime attempt tickets are never returned, even when the App has not
// consumed any steps. This host bound is deliberately stricter than the VM's
// returned-unused-escrow accounting; it bounds all offered attempts, including
// invalid bodies and disconnects, without predicting any App's actual cost.
struct Canary {
    std::chrono::seconds duration;
    std::atomic<std::uint64_t> attempted{0}, refused{0};

    bool allow() {
        auto seen = attempted.load();
        while (seen < canary_max_attempts) {
            if (attempted.compare_exchange_weak(seen, seen + 1)) return true;
        }
        seen = refused.load();
        while (seen != UINT64_MAX && !refused.compare_exchange_weak(seen, seen + 1)) {}
        return false;
    }
};

Options parse(int argc, char** argv) {
    if ((argc != 5 && argc != 7) || argv[1] != option || std::string_view(argv[4]).empty())
        throw std::invalid_argument("expected --trusted-staged-v3 <approved record or exact SHA-256> <127.0.0.1:port> <image.nvr> [--drain-at-steps N | --canary-seconds N]");
    Options out{argv[4], argv[2], 0};
    std::string_view port = argv[3];
    constexpr std::string_view loopback = "127.0.0.1:";
    if (!port.starts_with(loopback)) throw std::invalid_argument("private staged service binds numeric IPv4 loopback only");
    port.remove_prefix(loopback.size());
    const auto [end, error] = std::from_chars(port.data(), port.data() + port.size(), out.port);
    if (error != std::errc{} || end != port.data() + port.size())
        throw std::invalid_argument("invalid private loopback port");
    if (argc == 7) {
        const std::string_view setting = argv[5], text = argv[6];
        std::uint64_t threshold{};
        const auto [after, failure] = std::from_chars(text.data(), text.data() + text.size(), threshold);
        const bool parsed = failure == std::errc{} && after == text.data() + text.size();
        if (setting == "--canary-seconds") {
            if (!parsed || threshold < static_cast<std::uint64_t>(minimum_canary.count()) ||
                threshold > static_cast<std::uint64_t>(maximum_canary.count()))
                throw std::invalid_argument("private canary duration must be 35 to 60 seconds");
            out.canary = std::chrono::seconds(threshold);
        } else if (setting == "--drain-at-steps") {
            if (!parsed || !threshold || threshold > ScopedStreamProfileV2::lifetime_steps - min_step_reserve)
                throw std::invalid_argument("step headroom requires a positive threshold and at least 16384 hard-limit reserve steps");
            out.drain_at_steps = threshold;
        } else {
            throw std::invalid_argument("unsupported private runner option");
        }
    }
    return out;
}

const char* phase(Service::Phase status) {
    switch (status) {
        case Service::Phase::Ready: return "ready";
        case Service::Phase::Draining: return "draining";
        case Service::Phase::Graceful: return "graceful";
        case Service::Phase::Forced: return "forced";
        case Service::Phase::Lost: return "lost";
        case Service::Phase::Replacing: return "replacing";
    }
    return "invalid";
}

struct Admission {
    std::size_t accepted = 0, refused = 0, peak = 0, exhausted = 0;
};

struct DescriptorSample {
    int total = -1;
    std::size_t sockets = 0, eventfds = 0, epoll = 0, other = 0, unresolved = 0;
};

DescriptorSample descriptors() {
    auto* directory = ::opendir("/proc/self/fd");
    if (!directory) return {};
    DescriptorSample sample{.total = 0};
    const auto probe = ::dirfd(directory);
    for (;;) {
        errno = 0;
        const auto* entry = ::readdir(directory);
        if (!entry) {
            if (errno != 0) sample.total = -1;
            break;
        }
        if (entry->d_name[0] == '.') continue;
        const std::string_view name = entry->d_name;
        int descriptor = -1;
        const auto [end, error] = std::from_chars(name.data(), name.data() + name.size(), descriptor);
        if (error == std::errc{} && end == name.data() + name.size() && descriptor == probe) continue;
        // Count every observed FD even if it closes before classification.
        // The scanner's exact descriptor is the only excluded entry.
        ++sample.total;
        char target[64];
        const auto size = ::readlinkat(probe, entry->d_name, target, sizeof(target));
        if (size < 0) { ++sample.unresolved; continue; }
        const std::string_view type(target, static_cast<std::size_t>(size));
        if (type.starts_with("socket:[")) ++sample.sockets;
        else if (type == "anon_inode:[eventfd]") ++sample.eventfds;
        else if (type == "anon_inode:[eventpoll]") ++sample.epoll;
        else ++sample.other;
    }
    (void)::closedir(directory);
    return sample;
}

void report(std::string_view event, std::uint16_t port, const Service::Snapshot& info,
            std::size_t connections, const Admission& admission, const HostAdmission::Snapshot& host,
            std::chrono::milliseconds drain_left = 0ms, std::string_view reason = {},
            const std::optional<Headroom>& headroom = {}, const Canary* canary = nullptr) {
    const auto& work = info.worker;
    const auto fds = descriptors();
    std::cout << "private-staged event=" << event << " phase=" << phase(info.phase)
              << " profile=" << Service::RetainedApproval::role << " init=" << Service::RetainedApproval::initialization
              << " port=" << port << " generation=" << info.generation << " pid=" << info.pid
              << " sockets=" << connections << " accepted=" << admission.accepted << " refused=" << admission.refused
              << " peak_sockets=" << admission.peak << " exhausted=" << admission.exhausted << " fds=" << fds.total
              << " fd_sockets=" << fds.sockets << " fd_eventfds=" << fds.eventfds << " fd_epoll=" << fds.epoll
              << " fd_other=" << fds.other << " fd_unresolved=" << fds.unresolved
              << " transports=" << host.transports << " requests=" << host.requests
              << " retiring_transports=" << host.retiring_transports
              << " drain_request_refusals=" << host.drain_request_refusals
              << " owners=" << info.connection_owners << " retained=" << work.owned
              << " uploading=" << work.uploading << " awaiting=" << work.unconfirmed
              << " active=" << work.confirmed_active << " confirmed=" << work.confirmed_total
              << " pre_vm_retired=" << work.retired_before_vm << " lost=" << work.lost
              << " staged_bytes=" << work.staged_bytes << " writers=" << work.writers
              << " drain_ms=" << drain_left.count();
    if (!reason.empty()) std::cout << " reason=" << reason;
    if (headroom) std::cout << " vm_steps=" << headroom->charged << " vm_step_limit=" << headroom->limit;
    if (canary) {
        std::cout << " canary_seconds=" << canary->duration.count()
                  << " canary_attempt_limit=" << canary_max_attempts
                  << " canary_attempts=" << canary->attempted.load()
                  << " canary_refusals=" << canary->refused.load();
        if (headroom && headroom->escrow) {
            const auto& cut = *headroom->escrow;
            std::cout << " vm_window=" << cut.window << " vm_service_reserve=" << cut.service
                      << " vm_reserved=" << cut.reserved << " vm_escrow_active=" << cut.active;
        }
    }
    std::cout << std::endl;
}

int run(Options args) {
    setup_signals();
    confinement::disable_core_files();
    confinement::protect_host();
    auto approved=Service::RetainedApproval::pin(args.image,args.manifest);
    const auto bind_generation=approved.binds_transport_generation();
    Service service(std::move(approved));
    auto ready = service.snapshot();
    const auto may_bind=[](const Service::Snapshot& cut) {
        return cut.phase==Service::Phase::Ready && Lifecycle::ready_to_bind({
            cut.pid,cut.generation,cut.connection_owners,cut.worker.owned,cut.worker.confirmed_total});
    };
    if (!may_bind(ready)) return 1;
    if (stopping.load()) {
        service.begin_drain(Clock::now());
        (void)service.join_drained();
        return 1;
    }

    std::optional<Canary> canary;
    std::optional<Headroom> headroom;
    if (args.canary) {
        canary.emplace(*args.canary);
        const auto grant = service.enable_request_escrow(ready.generation, canary_credit);
        if (!grant || grant->ceiling > ScopedStreamProfileV2::lifetime_steps ||
            grant->charged > grant->ceiling || grant->ceiling - grant->charged != canary_credit)
            throw std::invalid_argument("private canary requires an authenticated quiescent escrow grant");
        headroom = service.observe_execution_headroom(ready.generation, Clock::now() + scoped_stream_wire::headroom_wait);
        if (!headroom || !headroom->escrow || headroom->limit != ScopedStreamProfileV2::lifetime_steps ||
            headroom->charged != grant->charged || headroom->escrow->window != grant->ceiling ||
            headroom->escrow->service != scoped_stream_wire::escrow_service_reserve ||
            headroom->escrow->active || headroom->escrow->reserved || headroom->escrow_refusals)
            throw std::invalid_argument("private canary requires a matching authenticated unused escrow receipt");
    }
    if (args.drain_at_steps) {
        headroom = service.observe_execution_headroom(ready.generation, Clock::now() + scoped_stream_wire::headroom_wait);
        if (!headroom || headroom->charged >= *args.drain_at_steps)
            throw std::invalid_argument("step headroom policy has no authenticated startup headroom");
    }
    if (stopping.load() || !may_bind(service.snapshot())) return 1;

    const http::ListenEndpoint endpoint{std::string(Lifecycle::loopback),args.port,{}};
    const auto limits=Lifecycle::listener_limits();
    std::optional<http::ListenerSet> listener;
    listener.emplace(std::span(&endpoint, 1), limits); // after sealed App and lease startup
    const auto port = listener->endpoints().front().port;
    const auto address = "127.0.0.1:" + std::to_string(port);
    const auto localhost = "localhost:" + std::to_string(port);

    struct Connection {
        std::shared_ptr<std::atomic<bool>> exited;
        std::jthread join;
    };
    std::atomic<bool> connection_failure{false};
    HostAdmission host;
    std::stop_source close;
    std::vector<Connection> connections;
    connections.reserve(max_connections);
    struct Stop {
        std::stop_source& source;
        ~Stop() { source.request_stop(); }
    } stop{close};
    auto renewal = Clock::now() + 700ms, sample_after = Clock::now() + 25ms;
    const auto end = Clock::now() + args.canary.value_or(Lifecycle::normal_lifetime);
    std::size_t reports = 0;
    Admission admission;
    bool failed = false;
    std::string_view stop_reason;
    ready = service.snapshot();
    if (ready.phase != Service::Phase::Ready || stopping.load()) return 1;
    const auto canary_info = canary ? &*canary : nullptr;
    report("bound", port, ready, 0, admission, host.snapshot(), 0ms, {}, headroom, canary_info);
    while (!stopping.load() && Clock::now() < end) {
        std::erase_if(connections, [](const auto& connection) { return connection.exited->load(); });
        const auto state = service.snapshot();
        if (state.phase != Service::Phase::Ready || connection_failure.load()) {
            failed = true;
            stop_reason = "worker_failure";
            break;
        }
        const auto now = Clock::now();
        const bool snapshot = inspect.exchange(false) && reports < max_status;
        if (snapshot && !canary) {
            report("status", port, state, connections.size(), admission, host.snapshot(), 0ms, {}, headroom);
            ++reports;
        }
        if (now >= renewal) {
            if (!service.renew_lifecycle(state.generation, now + scoped_stream_wire::lease_window)) {
                failed = true;
                stop_reason = "lease_unavailable";
                break;
            }
            renewal = Clock::now() + 700ms;
        }
        if (args.drain_at_steps && Clock::now() >= sample_after) {
            const auto sample = service.observe_execution_headroom(state.generation, Clock::now() + scoped_stream_wire::headroom_wait);
            if (!sample) {
                failed = true;
                stop_reason = "headroom_unavailable";
                break;
            }
            headroom = sample;
            if (headroom->charged >= *args.drain_at_steps) {
                stop_reason = "step_headroom";
                break;
            }
            sample_after = Clock::now() + 25ms;
        }
        if (snapshot && canary) {
            const auto sample = service.observe_execution_headroom(state.generation, Clock::now() + scoped_stream_wire::headroom_wait);
            if (!sample || !sample->escrow || sample->escrow->window != headroom->escrow->window ||
                sample->limit != headroom->limit) {
                failed = true;
                stop_reason = "headroom_unavailable";
                break;
            }
            headroom = sample;
            report("status", port, service.snapshot(), connections.size(), admission, host.snapshot(), 0ms, {}, headroom, canary_info);
            ++reports;
        }
        auto entry = listener->accept_until(std::min(end, Clock::now() + 20ms));
        if (entry.status == http::AcceptStatus::Exhausted) {
            ++admission.exhausted;
            std::this_thread::sleep_for(20ms);
        }
        if (entry.status == http::AcceptStatus::Refused) {
            ++admission.refused;
            std::this_thread::sleep_for(2ms); // Bound the foreground rejection loop under sustained readiness.
        }
        if (entry.status != http::AcceptStatus::Accepted) continue;
        auto socket = std::move(*entry.connection);
        // ListenerSet closes over-cap accepted descriptors immediately.
        // Also guard the tracked owner count: a just-closed transport can
        // release its listener slot before its connection thread retires.
        if (connections.size() >= max_connections || !Lifecycle::eligible(socket)) {
            ++admission.refused;
            std::this_thread::sleep_for(2ms);
            continue;
        }
        if (stopping.load() || Clock::now() >= end) host.begin_drain();
        auto transport = host.admit_transport();
        if (!transport) {
            ++admission.refused;
            std::this_thread::sleep_for(2ms);
            continue;
        }
        auto exited = std::make_shared<std::atomic<bool>>(false);
        // This admission snapshot predates handing the origin socket to
        // any request callback. TLS or a client header cannot select it.
        connections.push_back({exited, std::jthread([&, exited, generation=state.generation, bind_generation, socket = std::move(socket),
                                                     transport = std::move(*transport)]() mutable {
            try {
                const http::ObservedTcpResponder respond = [&](const auto& head, auto& body, auto& writer,
                                                               auto deadline, const auto& disconnected) {
                    if (stopping.load() || Clock::now() >= end) host.begin_drain();
                    const auto hosts = std::ranges::count_if(head.headers, [](const auto& h) { return h.name == "host"; });
                    const bool allowed = hosts == 1 && std::ranges::any_of(head.headers, [&](const auto& h) {
                        return h.name == "host" && (h.value == address || h.value == localhost);
                    });
                    if (!allowed) {
                        if (writer.start(421, {}, 0) == http::StreamStatus::Ready) (void)writer.finish();
                        return;
                    }
                    auto request = transport.admit_request();
                    if (!request || (canary && !canary->allow())) {
                        if (writer.start(503, {}, 0) == http::StreamStatus::Ready) (void)writer.finish();
                        return;
                    }
                    if (bind_generation)
                        (void)service.serve_bound_duplex_loopback(generation,head,body,writer,Lifecycle::loopback,deadline,disconnected);
                    else
                        (void)service.serve_duplex_loopback(head,body,writer,Lifecycle::loopback,deadline,disconnected);
                };
                (void)std::move(socket).serve_observed(respond, close.get_token());
            } catch (...) { connection_failure.store(true); }
            transport.close();
            exited->store(true);
        })});
        ++admission.accepted;
        admission.peak = std::max(admission.peak, connections.size());
    }

    if (stop_reason.empty()) stop_reason = stopping.load() ? "operator_stop" : canary ? "canary_lifetime" : "run_lifetime";
    const auto drain_by = Clock::now()+Lifecycle::drain_window;
    host.begin_drain();
    service.begin_drain(drain_by);
    listener.reset();
    report("stopping", port, service.snapshot(), connections.size(), admission, host.snapshot(),
           std::max(0ms, std::chrono::duration_cast<std::chrono::milliseconds>(drain_by - Clock::now())), stop_reason, headroom, canary_info);
    const auto terminal = service.join_drained();
    // The reaped child's HTTP failures are still written by their owners.
    // Parked keep-alive connections are closed only after that bounded window.
    const auto finish_by = drain_by + http::late_response_window;
    while (host.snapshot().requests && Clock::now() < finish_by)
        std::this_thread::sleep_for(2ms);
    close.request_stop();
    connections.clear();
    report("exit", port, service.snapshot(), 0, admission, host.snapshot(), 0ms, stop_reason, headroom, canary_info);
    return !failed && !connection_failure.load() && terminal == Service::Phase::Graceful ? 0 : 1;
}
} // namespace

int main(int argc, char** argv) {
    try {
        if (argc > 1 && std::string_view(argv[1]) == worker::PreparedMuxProcess::command) {
            if (argc != 6 || std::string_view(argv[5]) != worker::PreparedMuxProcess::leased_scoped_duplex_role)
                throw std::invalid_argument("wrong private runner child role");
            return run_prepared_scoped_stream_child(argc, argv);
        }
        auto opts = parse(argc, argv);
        if (!worker::PreparedMuxProcess::spawn_supported()) return 77;
        return run(std::move(opts));
    } catch (const std::exception& e) {
        std::cerr << "private staged service: " << e.what() << '\n';
        return 1;
    }
}
