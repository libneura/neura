#include "server/prepared_scoped_stream.hpp"
#include "server/prepared_stream_supervisor.hpp"
#include "server/scoped_app_profile.hpp"
#include "server/scoped_stream_wire.hpp"
#include "server/scoped_ingress_credit.hpp"
#include "server/scoped_streaming_app.hpp"
#include "http_writer_mailbox_fixture.hpp"
#include "util/sha256.hpp"
#include "worker_exit_status.hpp"

#include <array>
#include <fstream>
#include <iostream>
#include <signal.h>
#include <sys/wait.h>

namespace {
using namespace neura;
using namespace server;
using namespace server::worker;
using namespace std::chrono_literals;
namespace tcp = neura::testing::http_writer_fixture;
using Supervisor = PreparedScopedStreamSupervisor;

void check(bool known, std::string_view detail) {
    if (!known) throw std::runtime_error(std::string(detail));
}

struct Gate {
    std::atomic<bool> owned{false}, release{false}, reset{false};
};

class Writer final : public http::ResponseWriter {
public:
    Writer(http::ResponseWriter& output, Gate* gate, Clock::time_point deadline, const std::function<bool()>& disconnected)
        : output_(output), gate_(gate), deadline_(deadline), disconnected_(disconnected) {}

    http::StreamStatus start(int code, const std::vector<http::Header>& headers,
                             std::optional<std::uint64_t> bytes) override {
        return output_.start(code, headers, bytes);
    }
    http::StreamStatus write(std::string_view bytes) override {
        const auto status = output_.write(bytes);
        if (!gate_ || status != http::StreamStatus::Ready || gate_->owned.exchange(true)) return status;
        while (!gate_->release && Clock::now() < deadline_) {
            if (disconnected_() && !gate_->reset.exchange(true) && cancel_) cancel_();
            std::this_thread::sleep_for(1ms);
        }
        return disconnected_() ? http::StreamStatus::Failed : status;
    }
    http::StreamStatus finish() override { return output_.finish(); }
    bool started() const override { return output_.started(); }
    void on_cancel(std::function<void()> callback) override {
        cancel_ = std::move(callback);
        output_.on_cancel(cancel_);
    }

private:
    http::ResponseWriter& output_;
    Gate* gate_;
    Clock::time_point deadline_;
    const std::function<bool()>& disconnected_;
    std::function<void()> cancel_{};
};

class Client {
public:
    Client(Supervisor& parent, std::string_view path, Gate* gate = nullptr, std::chrono::milliseconds timeout = 3s)
        : connection(open(parent, path, gate, timeout)) {}
    void close() {
        if (connection.value >= 0) platform::close_socket(connection.take());
    }
    void join() {
        close();
        for (auto& t : threads) if (t.joinable()) t.join();
        if (failure) std::rethrow_exception(failure);
    }
    void reset() {
        const linger immediate{1, 0};
        check(::setsockopt(connection.value, SOL_SOCKET, SO_LINGER, &immediate, sizeof(immediate)) == 0, "TCP reset setup");
        close();
    }

    std::string read_to(std::string_view marker, bool eof = false) {
        std::string result;
        const auto end = Clock::now() + 2300ms;
        while (Clock::now() < end && result.size() < 2048) {
            char block[256];
            const auto n = ::recv(connection.value, block, sizeof(block), MSG_DONTWAIT);
            if (n > 0) {
                result.append(block, n);
                if (!marker.empty() && result.find(marker) != std::string::npos) return result;
            } else if (!n && eof) return result;
            else if (n < 0 && (errno == EINTR || errno == EAGAIN || errno == EWOULDBLOCK)) std::this_thread::sleep_for(1ms);
            else break;
        }
        throw std::runtime_error("confined scoped stream missed expected HTTP boundary: " + result);
    }

    Supervisor::Result result = Supervisor::Result::Unavailable;

private:
    tcp::Fd open(Supervisor& parent, std::string_view path, Gate* gate, std::chrono::milliseconds timeout) {
        sockaddr_in at{};
        const auto listener = tcp::listen(at);
        return tcp::connect_using(at, listener.value, path, [this, &parent, gate](const auto& head, auto& owner, auto deadline,
                  const std::function<bool()>& disconnected) {
            try {
                Writer writer(owner, gate, deadline, disconnected);
                result = parent.serve_loopback(head, writer, "127.0.0.1", deadline, disconnected);
            } catch (...) { failure = std::current_exception(); }
        }, threads, timeout);
    }

    std::exception_ptr failure;
    std::vector<std::jthread> threads;
    tcp::Fd connection;
};

bool contains(std::string_view text, std::string_view fragment) { return text.find(fragment) != std::string_view::npos; }

void reaped(pid_t pid) {
    siginfo_t exact{};
    check(::waitid(P_PID, static_cast<id_t>(pid), &exact, WEXITED | WNOHANG | WNOWAIT) < 0 && errno == ECHILD,
          "confined scoped streaming did not reap exact child");
}

void confinement(pid_t child) {
    const auto counters = [](pid_t pid) {
        std::ifstream status("/proc/" + std::to_string(pid) + "/status");
        unsigned protections = 0, seccomp = 0, workers = 0, filters = 0;
        std::string row;
        while (std::getline(status, row)) {
            if (row.starts_with("NoNewPrivs:")) protections = std::stoul(row.substr(11));
            if (row.starts_with("Threads:")) workers = std::stoul(row.substr(8));
            if (row.starts_with("Seccomp:")) seccomp = std::stoul(row.substr(8));
            if (row.starts_with("Seccomp_filters:")) filters = std::stoul(row.substr(16));
        }
        return std::array{protections, seccomp, workers, filters};
    };
    const auto child_status = counters(child), parent_status = counters(::getpid());
    check(child_status[0] == 1 && child_status[1] == 2 && child_status[2] == 1 &&
          (!child_status[3] || child_status[3] > parent_status[3]),
          "persistent stream App did not share a single independently confined child owner");
}

void verify(const PreparedScopedStreamImage& image) {
    auto parent = Supervisor::prepare(image);
    const auto pid = parent->process_identity();
    check(pid > 0 && parent->phase() == Supervisor::Phase::Ready, "no authenticated two-lane child readiness");
    confinement(pid);
    Gate held;
    Client a(*parent, "/?alpha", &held);
    check(contains(a.read_to("/?alpha:11"), "Transfer-Encoding: chunked") && !held.release, "no live alpha prefix");

    Client b(*parent, "/?beta");
    check(contains(b.read_to("0\r\n\r\n"), "/?beta:12") && held.owned && !held.release &&
          parent->process_identity() == pid && ::kill(pid, 0) == 0,
          "peer did not complete in the same confined App heap while alpha's writer was holding credit");
    b.join();
    check(b.result == Supervisor::Result::Complete, "peer transport did not retire correctly");
    held.release = true;
    check(contains(a.read_to("0\r\n\r\n"), "|done"), "held producer did not resume its own stream");
    a.join();
    check(a.result == Supervisor::Result::Complete, "finished App stream was not retired");

    Gate abort, peer_hold;
    Client c(*parent, "/?reset", &abort);
    (void)c.read_to("/?reset:13");
    c.reset();
    const auto observed = Clock::now() + 700ms;
    while (!abort.reset && Clock::now() < observed) std::this_thread::sleep_for(1ms);
    check(abort.reset && !abort.release, "tested reset lacked an in-flight physical writer debt");
    Client d(*parent, "/?peer", &peer_hold);
    (void)d.read_to("/?peer:14");
    Client excess(*parent, "/?too-many-owned");
    check(contains(excess.read_to("503 Service Unavailable"), "503 Service Unavailable"),
          "reset reused the route before its physical ACK");
    excess.join();
    peer_hold.release = true;
    check(contains(d.read_to("0\r\n\r\n"), "|done"), "independent peer could not finish after other client reset");
    d.join();
    abort.release = true;
    c.join();
    check(c.result == Supervisor::Result::Truncated, "reset App stream was reported successful");

    // Allow the reactor to observe the final physical ACK / Done before
    // trying the next connection with a freshly generated route ID.
    const auto released = Clock::now() + 650ms;
    while (parent->retained_requests() && Clock::now() < released) std::this_thread::sleep_for(1ms);
    check(parent->retained_requests() == 0, "reset writer left physical credit after returning its exact ACK");
    Client fresh(*parent, "/?reused");
    check(contains(fresh.read_to("0\r\n\r\n"), "/?reused:15"), "retired generation affected the re-used App slot");
    fresh.join();

    Gate tail;
    Client e(*parent, "/?drain-live", &tail);
    (void)e.read_to("/?drain-live:16");
    parent->begin_drain(Clock::now() + 1s);
    Client denied(*parent, "/?after-drain");
    check(contains(denied.read_to("503 Service Unavailable"), "503 Service Unavailable"),
          "closed scoped streaming ingress admitted another request");
    denied.join();
    tail.release = true;
    check(contains(e.read_to("0\r\n\r\n"), "|done"), "drain cut already-admitted stream short");
    e.join();
    check(parent->join() == Supervisor::Phase::Graceful, "did not observe confined App root clean drain");
    reaped(pid);
}

void rolling(const PreparedScopedStreamImage& image) {
    auto parent = Supervisor::prepare(image);
    const auto child = parent->process_identity();
    Gate hold;
    Client prior(*parent, "/?before-renewal", &hold, 1500ms);
    check(contains(prior.read_to("/?before-renewal:11"), "Transfer-Encoding: chunked"),
          "prior generation did not own a live stream");
    // No ingress while an admitted writer holds credit. The bank ages
    // past the refresh threshold, but its original HTTP deadline remains.
    std::this_thread::sleep_for(scoped_wire::bank_refresh + 50ms);
    confinement(child);
    const auto exact = [&](unsigned i) {
        const auto path = "/?rolling-" + std::to_string(i);
        Client client(*parent, path);
        const auto response = client.read_to("0\r\n\r\n");
        check(contains(response, path + ':' + std::to_string(i)) && contains(response, "|done") &&
              parent->process_identity() == child && ::kill(child, 0) == 0,
              "renewal lost exact checked response/shared state in one authenticated App");
        client.join();
        check(client.result == Supervisor::Result::Complete, "rolling HTTP owner did not finish");
    };
    exact(12);
    const auto peer_retired = Clock::now() + 200ms;
    while (parent->retained_requests() > 1 && Clock::now() < peer_retired) std::this_thread::sleep_for(1ms);
    check(hold.owned && !hold.release && parent->retained_requests() == 1,
          "renewal borrowed or retired an older live writer's credit");
    // The gate releases only when its *original* HTTP deadline elapses.
    // Renewal must not make writer authorization or successful Finish legal.
    const auto residue = prior.read_to("", true);
    prior.join();
    check(!contains(residue, "0\r\n\r\n") && prior.result == Supervisor::Result::Truncated,
          "renewal extended a previously admitted HTTP stream");

    // > 2 complete banks force at least two different renewals; each
    // real response exposes the exact persistent counter in the single VM.
    for (unsigned value = 13; value <= 29; ++value) exact(value);
    Gate reset, tail;
    Client revoked(*parent, "/?post-renew-rst", &reset);
    (void)revoked.read_to("/?post-renew-rst:30");
    revoked.reset();
    const auto reset_by = Clock::now() + 350ms;
    while (!reset.reset && Clock::now() < reset_by) std::this_thread::sleep_for(1ms);
    check(reset.reset && !reset.release, "renewed route lost the separate physical actor on TCP reset");
    Client admitted(*parent, "/?post-renew-drain", &tail);
    (void)admitted.read_to("/?post-renew-drain:31");
    parent->begin_drain(Clock::now() + 1s);
    Client refused(*parent, "/?after-roll-drain");
    check(contains(refused.read_to("503 Service Unavailable"), "503 Service Unavailable"),
          "rolling bank reopened admission after graceful drain");
    refused.join();
    tail.release = true;
    check(contains(admitted.read_to("0\r\n\r\n"), "|done"), "renewed peer could not finish during drain");
    admitted.join();
    reset.release = true;
    revoked.join();
    check(admitted.result == Supervisor::Result::Complete && revoked.result == Supervisor::Result::Truncated &&
          parent->join() == Supervisor::Phase::Graceful, "rolling stream root could not drain exact physical owners");
    reaped(child);
}

void refuses_obsolete_grant(const char* image, bool renew);

void lifecycle_lease(const PreparedScopedStreamImage& image) {
    auto parent = Supervisor::prepare_leased(image);
    const auto started = Clock::now();
    const auto pid = parent->process_identity();
    confinement(pid);
    check(!parent->renew_lifecycle(Clock::now()) &&
          !parent->renew_lifecycle(Clock::now() + scoped_stream_wire::lease_window + 1s),
          "invalid lifecycle authority reached the worker");
    {
        Client first(*parent, "/?lease-first");
        check(contains(first.read_to("0\r\n\r\n"), "/?lease-first:11"), "leased role initial App request failed");
        first.join();
    }
    Gate original;
    Client early(*parent, "/?lease-original-request", &original, 850ms);
    (void)early.read_to("/?lease-original-request:12");
    std::this_thread::sleep_for(180ms);
    check(parent->renew_lifecycle(Clock::now() + scoped_stream_wire::lease_window), "renewal stalled on a physical writer");
    {
        Client peer(*parent, "/?lease-peer");
        check(contains(peer.read_to("0\r\n\r\n"), "/?lease-peer:13"),
              "lifecycle renewal blocked the exact independently owned peer");
        peer.join();
    }
    const auto untouched = early.read_to("", true);
    early.join();
    check(early.result == Supervisor::Result::Truncated && !contains(untouched, "0\r\n\r\n"),
          "lifecycle renewal extended the original HTTP request deadline");

    // All application time remains idle here. Each explicit extension gets
    // an ACK from this exact same authenticated worker; no restart or wait
    // on a new process can make that request counter persist.
    while (Clock::now() - started <= 10300ms) {
        std::this_thread::sleep_for(1050ms);
        check(parent->renew_lifecycle(Clock::now() + scoped_stream_wire::lease_window) &&
              parent->phase() == Supervisor::Phase::Ready &&
              parent->process_identity() == pid && ::kill(pid, 0) == 0,
              "authorized bounded owner could not keep same worker past legacy watchdog");
    }
    {
        Client later(*parent, "/?lease-later");
        check(contains(later.read_to("0\r\n\r\n"), "/?lease-later:14"), "leased lifecycle reset live guest state");
        later.join();
    }
    Gate blocked;
    Client held(*parent, "/?lease-expires", &blocked);
    (void)held.read_to("/?lease-expires:15");
    const auto expired = Clock::now() + 3s;
    while (parent->phase() == Supervisor::Phase::Ready && Clock::now() < expired) std::this_thread::sleep_for(1ms);
    check(parent->phase() != Supervisor::Phase::Ready && parent->join() == Supervisor::Phase::Forced &&
          !blocked.release && !parent->renew_lifecycle(Clock::now() + 2s),
          "missing lease did not hard-reap or late extension resurrected a process");
    reaped(pid);
    blocked.release = true;
    const auto suffix = held.read_to("", true);
    held.join();
    check(held.result == Supervisor::Result::Truncated && !contains(suffix, "0\r\n\r\n"),
          "expired process lease finished an already published response");
}

std::optional<nvm::Execution::ScopedAppCredit> idle_credit(Supervisor& parent, std::uint64_t amount) {
    const auto until = Clock::now() + 300ms;
    while (Clock::now() < until && parent.phase() == Supervisor::Phase::Ready) {
        if (auto receipt = parent.grant_execution_credit(amount)) return receipt;
        std::this_thread::sleep_for(1ms);
    }
    return {};
}

void scoped_execution_credit(const PreparedScopedStreamImage& image, bool renew) {
    auto parent = Supervisor::prepare_leased(image);
    const auto pid = parent->process_identity();
    constexpr std::uint64_t tiny = 512;
    check(!parent->grant_execution_credit(0) && !parent->grant_execution_credit(nvm::Execution::max_scoped_app_credit + 1),
          "invalid epoch credit was accepted");
    const auto initial = idle_credit(*parent, tiny);
    check(initial && initial->generation && initial->charged &&
          initial->ceiling == initial->charged + tiny, "initial exact SDK credit did not mint from charged usage");
    unsigned completed = 0;
    auto latest = initial;
    constexpr unsigned trials = 18;
    for (unsigned i = 0; i < trials; ++i) {
        const auto path = "/?credit-" + std::to_string(i);
        Client request(*parent, path);
        const auto packet = request.read_to("0\r\n\r\n", /*eof=*/true);
        request.join();
        if (request.result != Supervisor::Result::Complete) {
            check(!renew && !contains(packet, "0\r\n\r\n"), "authorized epoch lost HTTP correctness");
            break;
        }
        ++completed;
        check(contains(packet, path + ':' + std::to_string(10 + completed)) && contains(packet, "0\r\n\r\n"),
              "credited request did not preserve the exact counter in the same VM");
        if (renew) {
            auto grant = idle_credit(*parent, tiny);
            check(grant && grant->charged > latest->charged && grant->ceiling == grant->charged + tiny &&
                  grant->generation > latest->generation && parent->process_identity() == pid &&
                  ::kill(pid, 0) == 0, "credit reset counters or rehosted the App");
            latest = grant;
        }
    }
    if (!renew) {
        const auto loss = Clock::now() + 500ms;
        while (parent->phase() == Supervisor::Phase::Ready && Clock::now() < loss) std::this_thread::sleep_for(1ms);
        check(completed && completed < trials && parent->phase() != Supervisor::Phase::Ready &&
              parent->join() == Supervisor::Phase::Lost && !parent->grant_execution_credit(4096),
              "same SDK workload escaped its original credit without renewal or rescued an exhausted process");
        reaped(pid);
        neura::testing::expect_trapped_or_stopped_worker(pid, "a workload past its execution credit");
        return;
    }
    check(completed == trials && latest->charged > initial->ceiling,
          "renewed workload never actually outspent the initial cumulative cap");

    // Make the outer credit room larger than the request cap, then prove a
    // still-owned exact scope cannot get refreshed during a hard local fault.
    check(idle_credit(*parent, 24'000).has_value(), "could not prepare independent request-budget proof");
    Gate held;
    Client fault(*parent, "/?post-close-fault", &held);
    (void)fault.read_to("/?post-close-fault:29");
    check(!parent->grant_execution_credit(24'000), "active physical route illegally replenished execution credit");
    held.release = true;
    const auto residue = fault.read_to("", true);
    fault.join();
    check(fault.result == Supervisor::Result::Truncated && !contains(residue, "0\r\n\r\n") &&
          parent->join() == Supervisor::Phase::Lost && !parent->grant_execution_credit(4096),
          "large process credit bypassed a hard request cap or rescued terminal execution");
    reaped(pid);
    neura::testing::expect_trapped_or_stopped_worker(pid, "a request past its own cap");
}

void lifecycle_graceful(const PreparedScopedStreamImage& image) {
    auto parent = Supervisor::prepare_leased(image);
    Gate gate;
    Client admitted(*parent, "/?leased-graceful", &gate);
    (void)admitted.read_to("/?leased-graceful:11");
    parent->begin_drain(Clock::now() + 1s);
    check(!parent->renew_lifecycle(Clock::now() + scoped_stream_wire::lease_window),
          "graceful drain allowed a new supervisory lease");
    gate.release = true;
    check(contains(admitted.read_to("0\r\n\r\n"), "|done"), "valid claimed lease prevented eligible drain");
    admitted.join();
    check(admitted.result == Supervisor::Result::Complete && parent->join() == Supervisor::Phase::Graceful,
          "leased service did not retire its pin and worker on graceful drain");
    reaped(parent->process_identity());
}

void refuses_stale_lease(const char* image);

void forced(const PreparedScopedStreamImage& image) {
    auto parent = Supervisor::prepare(image);
    Gate gate;
    Client client(*parent, "/?force", &gate);
    (void)client.read_to("/?force:11");
    const auto child = parent->process_identity();
    const auto cutoff = Clock::now() + 120ms;
    parent->begin_drain(cutoff);
    parent->begin_drain(cutoff + 1s); // Cannot extend the hard owner deadline.
    check(parent->join() == Supervisor::Phase::Forced && !gate.release &&
          Clock::now() >= cutoff && Clock::now() - cutoff < 750ms,
          "hard scoped stream drain waited for stalled TCP writer or extended its cutoff");
    reaped(child);
    gate.release = true;
    const auto residue = client.read_to("", true);
    client.join();
    check(client.result == Supervisor::Result::Truncated && !contains(residue, "0\r\n\r\n"),
          "forced process reap emitted a successful wire terminator");
}

void fault_after_close(const PreparedScopedStreamImage& image) {
    auto parent = Supervisor::prepare(image);
    const auto child = parent->process_identity();
    Client client(*parent, "/?post-close-fault");
    const auto prefix = client.read_to("", true);
    client.join();
    check(client.result == Supervisor::Result::Truncated && contains(prefix, "/?post-close-fault:11") &&
          contains(prefix, "|done") && !contains(prefix, "0\r\n\r\n") &&
          parent->join() == Supervisor::Phase::Lost,
          "failed confined App sent a complete stream or lost its legitimate committed prefix");
    reaped(child);
    neura::testing::expect_trapped_or_stopped_worker(child, "a fault after the body was closed");
}

#include "prepared_scoped_duplex_fixture.hpp"

ImageDigest digest(const char* file) {
    std::ifstream input(file, std::ios::binary);
    check(bool(input), "missing SDK image");
    const std::vector<std::uint8_t> input_bytes{std::istreambuf_iterator<char>(input), {}};
    util::Sha256 sha;
    sha.update(input_bytes);
    return sha.finish();
}

void refuses_obsolete_grant(const char* image, bool renew) {
    namespace wire_profile = scoped_stream_wire;
    auto child = PreparedMuxProcess::start_reviewed_scoped_stream(
        PreparedMuxImage::pin(image, digest(image)), Clock::now() + 2s);
    const auto pid = child.pid();
    const auto old = child.receive_anchors(Clock::now() + 2s);
    WorkerMuxSocket wire(child.release_socket(), PeerRole::Host, wire_profile::limits, 1024, 73);
    const auto until = Clock::now() + 2s;
    const auto send = [&](MuxPacket packet) {
        check(wire.queue(packet) == MuxResult::Accepted, "could not submit real v2 control/assignment packet");
        while (wire.writing() && Clock::now() < until) {
            const auto status = wire.write_once();
            check(!wire_profile::bad(status), "reviewed v2 channel closed early");
            if (status != MuxIo::Progress) std::this_thread::sleep_for(1ms);
        }
        check(!wire.writing(), "reviewed v2 packet write timed out");
    };
    const auto collect = [&](MuxKey expected, auto&& handle) {
        while (Clock::now() < until) {
            const auto status = wire.read_once();
            check(!wire_profile::bad(status), "reviewed v2 refused current valid generation");
            if (const auto key = wire.received()) {
                check(*key == expected, "unexpected reviewed v2 receive generation");
                auto frame = wire.pop(*key);
                check(frame.has_value(), "missing reviewed v2 receipt");
                handle(*frame);
                if (frame->kind == FrameKind::Done) {
                    check(wire.retire(expected), "valid reviewed v2 stream did not retire");
                    return;
                }
            } else if (status != MuxIo::Progress) std::this_thread::sleep_for(1ms);
        }
        throw std::runtime_error("reviewed v2 receipt did not complete");
    };
    nvm::ServerRequest request;
    request.method = "GET";
    request.target = "/?grant-identity";
    request.scheme = "http";
    const MuxDeadline grant{1'000'000'000, MuxDeadline::anchor_device, old.front()};
    if (renew) {
        const MuxKey key{wire_profile::control_slot, 1};
        send({key, Direction::HostToWorker, 0, FrameKind::Assign, scoped_wire::encode(scoped_wire::Control::Renew)});
        send({key, Direction::HostToWorker, 1, FrameKind::BodyEnd, {}});
        std::vector<std::uint8_t> bytes;
        collect(key, [&](const Frame& frame) {
            if (frame.kind == FrameKind::BodyChunk) bytes.insert(bytes.end(), frame.body.begin(), frame.body.end());
        });
        const auto bank = MuxClock::decode_anchor(bytes);
        check(bank && wire_profile::next_bank(old, *bank), "new control generation reused or skipped bank tokens");
    } else {
        const MuxKey key{0, 1};
        send({key, Direction::HostToWorker, 0, FrameKind::Assign, encode_assign(request), grant});
        send({key, Direction::HostToWorker, 1, FrameKind::Cancel, {}});
        send({key, Direction::HostToWorker, 2, FrameKind::BodyEnd, {}});
        collect(key, [](const Frame& frame) {
            if (frame.kind == FrameKind::Head) {
                const auto head = decode_head(frame.body);
                check(head && head->status == 503 && head->body_length == 0, "cancelled grant reached guest execution");
            }
        });
    }
    const MuxKey obsolete{0, renew ? 1u : 2u};
    send({obsolete, Direction::HostToWorker, 0, FrameKind::Assign, encode_assign(request), grant});
    bool closed = false;
    while (!closed && Clock::now() < until) {
        const auto status = wire.read_once();
        check(!wire.received(), "obsolete reviewed v2 grant reached an application responder");
        closed = wire_profile::bad(status);
        if (!closed) std::this_thread::sleep_for(1ms);
    }
    check(closed && !child.reap_until(Clock::now() + 1s) && child.pid() < 0,
          "reviewed v2 did not fail closed and reap on obsolete clock authority");
    reaped(pid);
}

void refuses_stale_execution_credit(const char* file) {
    std::ifstream image(file, std::ios::binary);
    check(bool(image), "missing compiled scoped image for exact VM authority check");
    const std::vector<std::uint8_t> bytes{std::istreambuf_iterator<char>(image), {}};
    ScopedStreamingAppV2 app(std::make_shared<const nvr::Image>(nvr::load(bytes)), /*supervised_credits=*/true);
    const auto until = Clock::now() + 1s;
    std::optional<nvm::Execution::ScopedAppCredit> first;
    for (std::uint32_t generation = 1; !first && !app.failed() && Clock::now() < until; ++generation) {
        app.step();
        first = app.grant_execution_credit(generation, 512);
    }
    check(first && !app.grant_execution_credit(first->generation, 2048) &&
          !app.grant_execution_credit(first->generation - 1, 2048),
          "old execution-credit control generations minted new VM allowance");
    const auto pending = app.enqueue("/?queued-credit", Clock::now() + 1s);
    const auto refused = first->generation + 1;
    check(pending && !app.grant_execution_credit(refused, 512) && app.cancel(pending->key) &&
          app.take(pending->key) == ScopedStreamLease::Terminal::AbortedBeforePublication &&
          !app.grant_execution_credit(refused, 512),
          "queued request or its later retirement improperly refreshed old credit authority");
    const auto successor = app.grant_execution_credit(refused + 1, 512);
    check(successor && successor->generation > first->generation &&
          successor->charged == first->charged && successor->ceiling == first->ceiling,
          "an idle successor carried prior unused credit or changed charged steps");
}

void refuses_stale_lease(const char* image) {
    const auto pin = PreparedMuxImage::pin(image, digest(image));
    const auto closed_without_output = [&](PreparedMuxProcess& child, WorkerMuxSocket& wire, Clock::time_point until) {
        const auto pid = child.pid();
        bool closed = false;
        while (!closed && Clock::now() < until) {
            const auto status = wire.read_once();
            check(!wire.received(), "lease wire published a reply without current authority");
            closed = scoped_stream_wire::bad(status);
            if (!closed) std::this_thread::sleep_for(1ms);
        }
        check(closed && !child.reap_until(Clock::now() + 1s) && child.pid() < 0,
              "missing or stale lease did not make the confined process exit autonomously");
        reaped(pid);
    };
    auto absent = PreparedMuxProcess::start_leased_scoped_stream(pin, Clock::now() + 2s);
    (void)absent.receive_anchors(Clock::now() + 2s);
    WorkerMuxSocket idle(absent.release_socket(), PeerRole::Host, scoped_stream_wire::limits, 1024, 73);
    const auto minimum_idle = Clock::now() + 1600ms;
    closed_without_output(absent, idle, Clock::now() + 3s);
    check(Clock::now() >= minimum_idle, "unleased child terminated before its bounded bootstrap window");
    namespace protocol = scoped_stream_wire;
    const auto check_role = [&](bool leased) {
        auto child = leased ? PreparedMuxProcess::start_leased_scoped_stream(pin, Clock::now() + 2s)
                            : PreparedMuxProcess::start_reviewed_scoped_stream(pin, Clock::now() + 2s);
        (void)child.receive_anchors(Clock::now() + 2s);
        WorkerMuxSocket wire(child.release_socket(), PeerRole::Host, protocol::limits, 1024, 73);
        const auto until = Clock::now() + 2s;
        const auto send = [&](MuxKey key, FrameKind kind, std::vector<std::uint8_t> body,
                              std::optional<MuxDeadline> grant = std::nullopt) {
            check(wire.queue({key, Direction::HostToWorker, kind == FrameKind::Assign ? 0u : 1u,
                              kind, std::move(body), grant}) == MuxResult::Accepted,
                  "could not encode authenticated lifecycle check");
            while (wire.writing() && Clock::now() < until)
                check(!protocol::bad(wire.write_once()), "lifecycle control send failed before validation");
            check(!wire.writing(), "lifecycle control send timed out");
        };
        const auto collect = [&](MuxKey expected) {
            std::vector<std::uint8_t> bytes;
            while (Clock::now() < until) {
                const auto status = wire.read_once();
                check(!protocol::bad(status), "authorized lifecycle frame was rejected");
                if (const auto key = wire.received()) {
                    check(*key == expected, "unexpected process lease response route");
                    const auto frame = wire.pop(*key);
                    check(frame.has_value(), "missing process lease control response");
                    if (frame->kind == FrameKind::BodyChunk)
                        bytes.insert(bytes.end(), frame->body.begin(), frame->body.end());
                    if (frame->kind == FrameKind::Done) {
                        check(wire.retire(expected), "process lease control response did not retire");
                        return bytes;
                    }
                } else if (status != MuxIo::Progress) std::this_thread::sleep_for(1ms);
            }
            throw std::runtime_error("missing bounded process lease response");
        };
        std::uint64_t token = 1, generation = 1;
        if (leased) {
            const MuxKey probe{protocol::control_slot, generation++};
            send(probe, FrameKind::Assign, protocol::encode_control(protocol::Control::ProbeLease));
            send(probe, FrameKind::BodyEnd, {});
            const auto nonce = collect(probe);
            check(nonce.size() == protocol::lease_probe_size, "process lease probe was not exact");
            token = mux::read_le(nonce);
            const MuxKey commit{protocol::control_slot, generation++};
            send(commit, FrameKind::Assign, protocol::encode_control(protocol::Control::CommitLease),
                 MuxDeadline{2'400'000'000, protocol::lease_device, token});
            send(commit, FrameKind::BodyEnd, {});
            check(collect(commit).empty(), "commit ACK should not issue another challenge");
        }
        send({protocol::control_slot, generation}, FrameKind::Assign,
             protocol::encode_control(protocol::Control::CommitLease),
             MuxDeadline{2'400'000'000, protocol::lease_device, token});
        closed_without_output(child, wire, until);
    };
    check_role(true); // consumed challenge is refused even in a new generation
    check_role(false); // valid-shaped leased control is refused by the finite role
}

void ingress_credit_contract() {
    using namespace neura::server::worker::bounded_ingress;
    CreditWindow parent, child;
    CreditedChunk writer;
    const Credit first{1,0,64};
    const std::vector<std::uint8_t> golden{1,0,0,0,4,0x4d,0x57,0x4e,0,0,0,0,64,0,0,0};
    check(encode_credit(first)==golden && decode_credit(golden)==first,"V3 ingress wire golden bytes changed");
    check(child.prepare(0,0,65) && child.offered() && child.pending()==first &&
          !child.echo(first) && !child.permits(1) && !child.prepare(0,0,65),
          "unpublished worker credit accepted an early echo, body or replacement");
    // No publication transition on backpressure; the exact next attempt
    // must retain the byte geometry and Call identity.
    check(child.offered() && child.mark_published() && !child.mark_published() &&
          !parent.accept_published({1,1,64},0,0,65) && !parent.accept_published({2,0,64},0,0,65) &&
          !parent.accept_published({1,0,63},0,0,65) && !parent.pending() &&
          parent.accept_published(first,0,0,65) && !parent.accept_published(first,0,0,65) &&
          !parent.permits(1),"host accepted wrong call, offset, credit size, duplicate or premature data");
    check(writer.stage(std::vector<std::uint8_t>(64,0xa5)) && !writer.stage({1}) &&
          writer.bytes().size()==64 && writer.bytes().front()==0xa5,
          "one bounded responder-owned chunk was overwritten");
    check(parent.echo(first) && child.echo(first) && !child.echo(first) &&
          parent.permits(writer.size()) && child.permits(64) && !child.permits(65) && !child.permits(0),
          "matching echo did not grant exactly the credited nonempty chunk");
    parent.clear(); child.clear(); writer.clear();
    check(writer.empty() && !writer.stage({}) && !writer.stage(std::vector<std::uint8_t>(65,0)) &&
          child.prepare(1,64,65) && child.mark_published() && child.pending()==Credit{2,64,1},
          "short tail did not get exact next geometry");
    child.close_worker_input(); // Cancel or BodyEnd races a published Call.
    check(child.pending()==Credit{2,64,1} && !child.echo(first) && child.echo({2,64,1}) &&
          !child.echo({2,64,1}),"cancelled input failed exact late echo tombstone");
    child.close_worker_input();
    check(!child.pending() && !child.permits(1),"cancelled echoed input retained byte authority");
    check(child.prepare(7,0,3) && child.pending()==Credit{8,0,3},"credit was not derived from adapter Call cursor");
    child.close_worker_input();
    check(!child.pending() && !child.echo({8,0,3}) && !CreditWindow::next(256,255,256) &&
          !CreditWindow::next(0,0,257) && !CreditWindow::next(0,0,0) &&
          CreditWindow::next(255,255,256)==Credit{256,255,1},
          "terminal route/byte/call boundaries changed");
}

template<class Test>
bool refuses(Test&& test) {
    try { test(); } catch (const std::invalid_argument&) { return true; }
    return false;
}
} // namespace

int main(int argc, char** argv) {
    try {
        if (argc == 2 && std::string_view(argv[1]) == "--ingress-credit-contract") {
            ingress_credit_contract();
            std::cout << "V3 ingress credit wire golden and bounded late echo passed\n";
            return 0;
        }
        if (argc == 6 && std::string_view(argv[1]) == PreparedMuxProcess::command &&
            (std::string_view(argv[5]) == PreparedMuxProcess::reviewed_scoped_stream_role ||
             std::string_view(argv[5]) == PreparedMuxProcess::leased_scoped_stream_role ||
             std::string_view(argv[5]) == PreparedMuxProcess::leased_scoped_duplex_role)) {
            check(refuses([&] { (void)run_prepared_mux_worker(argc, argv); }) &&
                  refuses([&] { (void)run_prepared_stream_supervisor_child(argc, argv); }) &&
                  refuses([&] { (void)run_prepared_reviewed_scoped_app(argc, argv,
                      [](int, ScopedAppProfileV1, std::size_t) -> std::unique_ptr<PreparedScopedFixture> { return nullptr; }); }),
                  "existing role accepted exact new v2 stream child arguments");
            return run_prepared_scoped_stream_child(argc, argv);
        }
        if (argc == 5 && std::string_view(argv[1]) == "--verify-scoped-duplex") {
            if (!PreparedMuxProcess::spawn_supported()) return 77;
            for (int i = 3; i < argc; ++i) {
                bool refused = false;
                try { (void)Supervisor::prepare_duplex(PreparedScopedStreamImage::pin(argv[i], digest(argv[i]))); }
                catch (const std::runtime_error& e) { refused = contains(e.what(), "authenticate"); }
                check(refused, "bodyless or foreign provider reached private V3 readiness");
            }
            const auto approved = PreparedScopedStreamImage::pin(argv[2], digest(argv[2]));
            bool old_refused = false;
            try { (void)Supervisor::prepare_leased(approved); }
            catch (const std::runtime_error& e) { old_refused = contains(e.what(), "authenticate"); }
            check(old_refused, "leased V2 accepted the new typed scoped body ABI");
            duplex_end_to_end(approved);
            duplex_graceful(approved);
            duplex_worker_recovery(argv[2], argv[4]);
            duplex_replacement_refused(argv[2]);
            duplex_lifecycle_smoke(argv[2]);
            duplex_request_escrow(argv[2]);
            duplex_stale_frame(argv[2]);
            std::cout << "private staged V3: same retained heap beyond 10s, slow/reset input, typed output, exact reap/drain, explicit fresh-generation recovery\n";
            return 0;
        }
        check(argc == 4, "expected actual v2 stream, v1 buffered, and unsupported-provider SDK images");
        if (!PreparedMuxProcess::spawn_supported()) return 77;
        for (int i = 2; i != argc; ++i) {
            for (bool leased : {false, true}) {
                bool refused = false;
                const auto denied = PreparedScopedStreamImage::pin(argv[i], digest(argv[i]));
                try {
                    if (leased) (void)Supervisor::prepare_leased(denied);
                    else (void)Supervisor::prepare(denied);
                } catch (const std::runtime_error& e) { refused = contains(e.what(), "authenticate"); }
                check(refused, "confined v2 became Ready with a buffered or forbidden-provider SDK App");
            }
        }
        const auto image = PreparedScopedStreamImage::pin(argv[1], digest(argv[1]));
        verify(image);
        rolling(image);
        lifecycle_lease(image);
        lifecycle_graceful(image);
        scoped_execution_credit(image, false);
        scoped_execution_credit(image, true);
        refuses_stale_execution_credit(argv[1]);
        refuses_stale_lease(argv[1]);
        refuses_obsolete_grant(argv[1], true);
        refuses_obsolete_grant(argv[1], false);
        forced(image);
        fault_after_close(image);
        std::cout << "confined persistent two-lane scoped v2 streaming passed\n";
        return 0;
    } catch (const std::exception& error) {
        std::cerr << error.what() << '\n';
        return 1;
    }
}
