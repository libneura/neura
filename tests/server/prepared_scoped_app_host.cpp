#include "prepared_scoped_fixture.hpp"
#include "server/prepared_scoped_supervisor_core.hpp"
#include "http_writer_mailbox_fixture.hpp"
#include "prepared_scoped_permits_matrix.hpp"
#include "util/sha256.hpp"

#include <csignal>
#include <fstream>
#include <iostream>
#include <future>
#include <sys/wait.h>

using namespace neura;
using namespace neura::server;
using namespace neura::server::worker;
using namespace std::chrono_literals;
namespace tcp = neura::testing::http_writer_fixture;

void check(bool ok, const char* message) {
    if (!ok) throw std::runtime_error(message);
}

std::vector<std::uint8_t> sdk_image_bytes(const char* image) {
    std::ifstream file(image, std::ios::binary);
    check(static_cast<bool>(file), "missing prepared scoped SDK image");
    return {std::istreambuf_iterator<char>(file), std::istreambuf_iterator<char>{}};
}

ImageDigest pin(const char* image) {
    util::Sha256 digest;
    digest.update(sdk_image_bytes(image));
    return digest.finish();
}

struct DiagnosticBodyEnd {
    std::atomic<bool> hold{false};
    bool ready() const noexcept { return !hold.load(); }
};
struct DiagnosticBeforeReap {
    std::function<void()> callback;
    void operator()() const { if (callback) callback(); }
};

class Child final : public server::detail::ScopedSupervisorCore<DiagnosticBodyEnd, DiagnosticBeforeReap> {
    using Core = server::detail::ScopedSupervisorCore<DiagnosticBodyEnd, DiagnosticBeforeReap>;
public:
    explicit Child(const PreparedMuxImage& image, std::uint32_t ingress_slots = testing::scoped_wire::app_slots,
                   std::function<void()> before_reap = {})
        : Child(PreparedMuxProcess::start_scoped_fixture("/proc/self/exe", image, MuxClock::anchor_count, Clock::now() + 3s),
                ingress_slots, std::move(before_reap)) {}

    explicit Child(PreparedMuxProcess launched, std::uint32_t ingress_slots = testing::scoped_wire::app_slots,
                   std::function<void()> before_reap = {})
        : Core(std::move(launched), ingress_slots, Clock::now() + 2s, Clock::now() + 24s,
               {std::move(before_reap)}) {}

    void hold_fixture_body_end(bool hold) { relay.body_end_policy().hold.store(hold); }
    void exited(bool graceful) {
        if (graceful) relay.begin_drain(); // Never extends an existing cutoff.
        (void)join();
        if (graceful && failure) std::rethrow_exception(failure);
        if (graceful) check(state() == Phase::Graceful && process.pid() < 0,
                            "bounded scoped worker did not drain and exit cleanly");
        else check(failure != nullptr && process.pid() < 0, "scoped worker loss was not confirmed before HTTP recovery");
    }
};

void succeeds(const PreparedMuxImage& image) {
    Child child(image);
    sockaddr_in at{};
    auto listener = tcp::listen(at);
    std::vector<std::jthread> responders;
    auto req = [&](std::string_view target) {
        return tcp::connect(at, listener.value, target, child.mailbox, responders);
    };
    const auto actual = child.original_pid;
    auto keepalive = req("/?alpha");
    check(tcp::reply(keepalive.value) == std::pair<int, std::string>{200, "alpha:11"},
          "first isolated scoped HTTP response changed");
    {
        auto held = req("/?hold-worker");
        const auto started_by = Clock::now() + 500ms;
        while (child.relay.assigned < 2 && Clock::now() < started_by) std::this_thread::sleep_for(1ms);
        check(child.relay.assigned == 2, "worker hold scope was not sent");
        // Renew an aged bank while the isolated child is still waiting
        // in an actual request scope, not only at quiescent boundaries.
        std::this_thread::sleep_for(testing::scoped_wire::bank_refresh);
        {
            auto r = req("/?peer");
            check(tcp::reply(r.value) == std::pair<int, std::string>{200, "peer:12"},
                  "other scope could not progress using the same isolated heap");
        }
        check(tcp::reply(held.value).first == 504, "worker hold exceeded the original HTTP deadline");
        check(child.relay.renewed >= 1, "aged bank did not renew alongside a held scope");
    }
    {
        constexpr std::string_view following = "GET /?after-deadline HTTP/1.1\r\nHost: localhost\r\n\r\n";
        check(::send(keepalive.value, following.data(), following.size(), MSG_NOSIGNAL) ==
              static_cast<ssize_t>(following.size()), "could not reuse the exact HTTP keep-alive connection");
        const auto observed = tcp::reply(keepalive.value);
        if (observed != std::pair<int, std::string>{200, "after-deadline:13"})
            throw std::runtime_error("cancelled scope changed the after-deadline response: " +
                                     std::to_string(observed.first) + "/" + observed.second +
                                     " assigned=" + std::to_string(child.relay.assigned.load()) +
                                     " retired=" + std::to_string(child.relay.retired.load()));
    }
    {
        auto reset = req("/?hold-worker");
        const auto accepted_by = Clock::now() + 500ms;
        while (child.relay.assigned < 5 && Clock::now() < accepted_by) std::this_thread::sleep_for(1ms);
        check(child.relay.assigned == 5, "HTTP reset fixture never assigned to the isolated worker");
        std::this_thread::sleep_for(30ms);
        const linger reset_now{1, 0};
        check(::setsockopt(reset.value, SOL_SOCKET, SO_LINGER, &reset_now, sizeof(reset_now)) == 0,
              "could not reset the loopback client");
    }
    {
        auto r = req("/?late");
        check(tcp::reply(r.value) == std::pair<int, std::string>{200, "late:14"},
              "same authenticated worker did not retain service state");
    }
    auto send_same_connection = [&](std::string target) {
        const std::string head = "GET " + target + " HTTP/1.1\r\nHost: localhost\r\n\r\n";
        check(::send(keepalive.value, head.data(), head.size(), MSG_NOSIGNAL) == static_cast<ssize_t>(head.size()),
              "could not continue on exact keep-alive socket");
        return tcp::reply(keepalive.value);
    };
    for (int i = 1; i <= 33; ++i) {
        const auto name = "rolling-" + std::to_string(i);
        check(send_same_connection("/?" + name) == std::pair<int, std::string>{200, name + ":" + std::to_string(14 + i)},
              "rolling admission lost persistent App state or request scope identity");
    }
    check(child.relay.renewed >= 4 && ::kill(actual, 0) == 0, "bank exhaustion restarted the prepared child");
    // The old bank actually expires. Demand, not a fabricated timestamp,
    // wakes the same App incarnation and requests an authenticated refresh.
    std::this_thread::sleep_for(5100ms);
    check(send_same_connection("/?after-idle") == std::pair<int, std::string>{200, "after-idle:48"},
          "expired bank did not re-open rolling admission in the same heap");
    {
        auto held = req("/?hold-worker");
        const auto accepted = Clock::now() + 500ms;
        while (child.relay.assigned < 41 && Clock::now() < accepted) std::this_thread::sleep_for(1ms);
        check(child.relay.assigned == 41, "drain did not have a real active scope");
        child.relay.begin_drain();
        auto rejected = req("/?after-drain");
        check(tcp::reply(rejected.value).first == 503, "draining worker admitted new HTTP work");
        check(tcp::reply(held.value).first == 504, "drain changed the already-admitted root deadline");
    }
    child.exited(true);
    platform::close_socket(keepalive.take());
    for (auto& responder : responders) responder.join();
    check(child.relay.drain_acked && child.relay.assigned == 41 && child.relay.retired == 41 && child.mailbox->active() == 0,
          "rolling worker session leaked physical credits or did not acknowledge drain");
    check(::waitpid(actual, nullptr, WNOHANG) == -1 && errno == ECHILD, "worker child not reaped");
}

void overload_recovers(const PreparedMuxImage& image) {
    // The parent may retain exactly one request beyond the authenticated
    // child's three physical slots (two structured guest lanes plus one
    // child-side queued request). Transport capacity is unchanged.
    constexpr auto physical_slots = testing::scoped_wire::app_slots;
    constexpr auto ingress_slots = physical_slots + 1;
    Child child(image, ingress_slots);
    sockaddr_in at{};
    const auto listener = tcp::listen(at);
    std::vector<std::jthread> responders;
    const auto req = [&](std::string_view target, std::chrono::milliseconds timeout = 4s) {
        return tcp::connect(at, listener.value, target, child.mailbox, responders, timeout);
    };
    const auto until = [](const auto& ready, const char* explanation) {
        const auto end = Clock::now() + 700ms;
        while (!ready() && Clock::now() < end) std::this_thread::sleep_for(1ms);
        check(ready(), explanation);
    };
    const auto reset = [](tcp::Fd& socket) {
        const linger immediately{1, 0};
        check(::setsockopt(socket.value, SOL_SOCKET, SO_LINGER, &immediately, sizeof(immediately)) == 0,
              "could not configure overload fixture TCP RST");
        platform::close_socket(socket.take());
    };

    auto first = req("/?hold-worker", 4900ms);
    {
        auto witness = req("/?observe-held");
        check(tcp::reply(witness.value) == std::pair<int, std::string>{200, "observe-held:11"},
              "overload did not start with an actually parked scoped request");
    }
    until([&] { return child.relay.retired == 1 && child.mailbox->active() == 1; },
          "parked witness did not release both its response and physical credit");

    auto second = req("/?hold-worker", 4900ms);
    until([&] { return child.relay.assigned == 3; }, "second holder did not commit first in wire order");
    auto waiting_in_child = req("/?inside");
    until([&] { return child.relay.assigned == 4; }, "third physical App slot was not used");
    auto waiting_at_host = req("/?not-forwarded-rst");
    until([&] { return child.mailbox->has_queued() && child.mailbox->active() == ingress_slots; },
          "could not fill the bounded ingress-only slot");

    auto retry = req("/?shed");
    check(tcp::reply(retry.value) == std::pair<int, std::string>{503, ""},
          "full live scoped worker did not shed a request at ingress");
    for (int i = 0; i < 12; ++i) {
        auto refused = req("/?never-run");
        check(tcp::reply(refused.value) == std::pair<int, std::string>{503, ""},
              "sustained overload exceeded the retained App request bound");
    }
    check(child.relay.assigned == 4 && child.relay.retired == 1 && child.mailbox->active() == ingress_slots,
          "refused requests consumed a physical route or released an unrelated credit");

    reset(waiting_at_host);
    until([&] { return !child.mailbox->has_queued() && child.mailbox->active() == physical_slots; },
          "uncommitted disconnected ingress request retained its credit");
    auto expires_at_host = req("/?not-forwarded-deadline", 400ms);
    until([&] { return child.mailbox->has_queued() && child.mailbox->active() == ingress_slots; },
          "deadline fixture was not admitted to the recovered ingress-only slot");
    check(tcp::reply(expires_at_host.value) == std::pair<int, std::string>{504, ""},
          "parent-queued request did not honor its original deadline under overload");
    until([&] { return !child.mailbox->has_queued() && child.mailbox->active() == physical_slots; },
          "uncommitted expired ingress request retained its credit");
    check(child.relay.assigned == 4 && child.relay.retired == 1,
          "disconnected or expired ingress request was forwarded to the child");

    // Free one real guest lane without restarting. The existing child
    // queue must progress before a retry; the live heap accounts for
    // precisely the witness and successful application scopes.
    reset(second);
    check(tcp::reply(waiting_in_child.value) == std::pair<int, std::string>{200, "inside:12"},
          "child-side waiting work was lost when one parked scope disconnected");
    constexpr std::string_view again = "GET /?recovered HTTP/1.1\r\nHost: localhost\r\n\r\n";
    check(::send(retry.value, again.data(), again.size(), MSG_NOSIGNAL) == static_cast<ssize_t>(again.size()) &&
          tcp::reply(retry.value) == std::pair<int, std::string>{200, "recovered:13"},
          "shed connection could not retry using the original authenticated App state");
    check(::kill(child.original_pid, 0) == 0, "overload recovery replaced the App process");
    reset(first);
    until([&] { return child.relay.retired == 5 && child.mailbox->active() == 0; },
          "overload recovery leaked physical or response credits");
    child.exited(true);
    check(child.relay.drain_acked && child.relay.assigned == 5 &&
          ::waitpid(child.original_pid, nullptr, WNOHANG) == -1 && errno == ECHILD,
          "recovered service failed to drain/reap without new assignments");
}

void rejects_old_bank(const PreparedMuxImage& image) {
    using testing::scoped_wire::Control;
    auto child = PreparedMuxProcess::start_scoped_fixture("/proc/self/exe", image, MuxClock::anchor_count, Clock::now() + 3s);
    const auto old = child.receive_anchors(Clock::now() + 2s);
    WorkerMuxSocket wire(child.release_socket(), PeerRole::Host, testing::scoped_wire::limits, 1024, 128);
    const auto until = Clock::now() + 2s;
    const auto send = [&](const MuxPacket& packet) {
        check(wire.queue(packet) == MuxResult::Accepted, "could not write prepared fixture protocol check");
        while (wire.writing() && Clock::now() < until) {
            const auto progress = wire.write_once();
            check(progress != MuxIo::Closed && progress != MuxIo::Error && progress != MuxIo::Protocol,
                  "unexpected scoped fixture close before test grant");
            if (progress != MuxIo::Progress) std::this_thread::sleep_for(1ms);
        }
        check(!wire.writing(), "prepared fixture protocol write timed out");
    };
    const MuxKey renewal{testing::scoped_wire::control_slot, 1};
    const auto request = testing::scoped_wire::encode(Control::Renew);
    send({renewal, Direction::HostToWorker, 0, FrameKind::Assign, request});
    send({renewal, Direction::HostToWorker, 1, FrameKind::BodyEnd, {}});
    std::vector<std::uint8_t> bank;
    bool done = false;
    while (!done && Clock::now() < until) {
        const auto event = wire.read_once();
        check(event != MuxIo::Closed && event != MuxIo::Error && event != MuxIo::Protocol,
              "child refused a valid control renewal");
        if (auto key = wire.received()) {
            check(*key == renewal, "rolling bank escaped its control generation");
            auto frame = wire.pop(*key);
            check(frame.has_value(), "missing control reply frame");
            if (frame->kind == FrameKind::BodyChunk)
                bank.insert(bank.end(), frame->body.begin(), frame->body.end());
            if (frame->kind == FrameKind::Done) done = true;
        } else if (event != MuxIo::Progress) std::this_thread::sleep_for(1ms);
    }
    const auto fresh = MuxClock::decode_anchor(bank);
    check(done && wire.retire(renewal) && fresh && fresh->front() > old.back(),
          "fixture did not actually publish a distinct modern clock bank");
    nvm::ServerRequest app;
    app.method = "GET";
    app.target = "/?old-anchor";
    app.scheme = "http";
    const auto assignment = encode_assign(app);
    send({MuxKey{0, 1}, Direction::HostToWorker, 0, FrameKind::Assign, assignment,
          MuxDeadline{1'000'000'000, MuxDeadline::anchor_device, old.front()}});
    bool closed = false;
    while (!closed && Clock::now() < until) {
        const auto event = wire.read_once();
        check(!wire.received(), "child acted on a replaced bank's obsolete grant");
        closed = event == MuxIo::Closed || event == MuxIo::Protocol || event == MuxIo::Error;
        if (!closed) std::this_thread::sleep_for(1ms);
    }
    check(closed && !child.reap_until(Clock::now() + 1s) && child.pid() < 0,
          "obsolete prior-bank grant did not fail closed");
}

void closes_idle(const PreparedMuxImage& image) {
    auto process = PreparedMuxProcess::start_scoped_fixture("/proc/self/exe", image, 8, Clock::now() + 3s);
    (void)process.receive_anchors(Clock::now() + 2s);
    const auto pid = process.pid();
    platform::close_socket(process.release_socket());
    check(process.reap_until(Clock::now() + 2s) && ::waitpid(pid, nullptr, WNOHANG) == -1 && errno == ECHILD,
          "scoped fixture did not drain and reap on idle supervisor close");
}

void supervisor_owns_graceful_eof(const PreparedMuxImage& image) {
    auto child = PreparedMuxProcess::start_scoped_fixture("/proc/self/exe", image, MuxClock::anchor_count, Clock::now() + 3s);
    (void)child.receive_anchors(Clock::now() + 2s);
    WorkerMuxSocket wire(child.release_socket(), PeerRole::Host, testing::scoped_wire::limits, 1024, 128);
    const MuxKey route{testing::scoped_wire::control_slot, 1};
    const auto request = testing::scoped_wire::encode(testing::scoped_wire::Control::Drain);
    const auto until = Clock::now() + 1s;
    const auto flush = [&] {
        while (wire.writing() && Clock::now() < until) {
            const auto result = wire.write_once();
            check(result != MuxIo::Closed && result != MuxIo::Protocol && result != MuxIo::Error,
                  "could not send authenticated drain handshake");
            if (result != MuxIo::Progress) std::this_thread::sleep_for(1ms);
        }
        check(!wire.writing(), "drain handshake write stalled");
    };
    check(wire.queue({route, Direction::HostToWorker, 0, FrameKind::Assign, request}) == MuxResult::Accepted,
          "could not queue drain command");
    flush();
    check(wire.queue({route, Direction::HostToWorker, 1, FrameKind::BodyEnd, {}}) == MuxResult::Accepted,
          "could not queue drain boundary");
    flush();
    bool done = false;
    while (!done && Clock::now() < until) {
        const auto event = wire.read_once();
        check(event != MuxIo::Closed && event != MuxIo::Error && event != MuxIo::Protocol,
              "child exited before supervisor retired the acknowledged drain");
        if (auto key = wire.received()) {
            const auto frame = wire.pop(*key);
            check(*key == route && frame.has_value(), "drain acknowledgement escaped its control generation");
            done = frame->kind == FrameKind::Done;
        } else if (event != MuxIo::Progress) std::this_thread::sleep_for(1ms);
    }
    check(done && wire.retire(route), "drain acknowledgment did not retire");
    // The empty App is already allowed to shut down its guest lanes. The
    // socket nevertheless must stay open until the supervisor's half-close.
    pollfd fd{wire.descriptor(), POLLIN, 0};
    check(::poll(&fd, 1, 80) == 0, "child independently closed acknowledged graceful transport");
    check(::shutdown(wire.descriptor(), SHUT_WR) == 0 && child.reap_until(Clock::now() + 2s),
          "acknowledged drain did not exit after explicit supervisor EOF");
}

void crashes(const PreparedMuxImage& image) {
    std::promise<void> observed_loss, allow_reap;
    auto loss = observed_loss.get_future();
    auto reap = allow_reap.get_future();
    Child child(image, testing::scoped_wire::app_slots, [&] {
        observed_loss.set_value();
        (void)reap.wait_for(2s); // Bound failure cleanup even if the test throws.
    });
    sockaddr_in at{};
    const auto listener = tcp::listen(at);
    std::vector<std::jthread> responders;
    {
        auto held = tcp::connect(at, listener.value, "/?hold-worker", child.mailbox, responders, 4s);
        {
            auto witness = tcp::connect(at, listener.value, "/?observe-held", child.mailbox, responders, 3s);
            check(tcp::reply(witness.value) == std::pair<int, std::string>{200, "observe-held:11"},
                  "fatal fixture did not establish the independent parked VM scope");
        }
        auto trigger = tcp::connect(at, listener.value, "/?trap", child.mailbox, responders);
        check(loss.wait_for(800ms) == std::future_status::ready,
              "supervisor did not identify isolated worker loss");
        {
            auto unavailable = tcp::connect(at, listener.value, "/?during-reap", child.mailbox, responders);
            check(tcp::reply(unavailable.value) == std::pair<int, std::string>{503, ""},
                  "admission reopened while a failed App was awaiting reap");
        }
        pollfd ongoing[2]{{trigger.value, POLLIN, 0}, {held.value, POLLIN, 0}};
        check(::poll(ongoing, 2, 0) == 0 && child.mailbox->active() == 2,
              "failure published a physical outcome or released its credits before reap");
        allow_reap.set_value();
        check(tcp::reply(trigger.value).first == 502, "trapped scoped worker published a staged HTTP success");
        check(tcp::reply(held.value).first == 502, "loss of whole worker did not fail its independent owned HTTP scope");
    }
    child.exited(false);
    Child replacement(image);
    {
        auto next = tcp::connect(at, listener.value, "/?restart", replacement.mailbox, responders);
        check(tcp::reply(next.value) == std::pair<int, std::string>{200, "restart:11"},
              "fresh worker inherited previous incarnation state or replayed an assignment");
    }
    replacement.exited(true);
}

void reviewed_concrete_embedding(const PreparedMuxImage& app) {
    using Supervisor = PreparedScopedSupervisor;
    using Phase = Supervisor::Phase;
    const auto refuses = []<class Call>(Call&& call) {
        try { call(); } catch (const std::logic_error&) { return true; }
        return false;
    };
    check(refuses([&] { (void)Supervisor::prepare(app, {.ingress_slots = 5}); }) &&
          refuses([&] { (void)Supervisor::prepare(app, {.startup_timeout = 4s}); }),
          "concrete reviewed supervisor admitted unsupported startup or ingress limits");

    auto supervisor = Supervisor::prepare(app, {.ingress_slots = 2});
    check(supervisor->ready() && refuses([&] { (void)supervisor->join(); }) &&
          refuses([&] { supervisor->begin_drain(Clock::time_point::max()); }),
          "concrete reviewed supervisor exposed unbounded wait or drain");
    sockaddr_in at{};
    const auto listener = tcp::listen(at);
    std::vector<std::jthread> responders;
    const auto connect = [&](std::string_view path) {
        return tcp::connect_using(at, listener.value, path, [&](const auto& head, auto& writer, auto deadline,
            const std::function<bool()>& disconnected) {
            // The actual test listener is bound to IPv4 loopback. All
            // responder callbacks and writers stay on this owner thread.
            supervisor->serve_loopback(head, writer, "127.0.0.1",
                head.target == "/?expired" ? Clock::time_point::min() : deadline, disconnected);
        }, responders, 2s);
    };
    auto first = connect("/?first-live");
    auto peer = connect("/?peer-live");
    const auto first_reply = tcp::reply(first.value), peer_reply = tcp::reply(peer.value);
    check(first_reply.first == 200 && peer_reply.first == 200 &&
          ((first_reply.second == "reviewed:88:/?first-live" && peer_reply.second == "reviewed:86:/?peer-live") ||
           (first_reply.second == "reviewed:86:/?first-live" && peer_reply.second == "reviewed:88:/?peer-live")),
          "concrete embedding did not accept two exact independent responses from one persistent heap");

    auto expired = connect("/?expired");
    check(tcp::reply(expired.value) == std::pair<int, std::string>{504, ""},
          "expired responder reached the reviewed App or received a renewed deadline");
    supervisor->begin_drain(Clock::now() + 1s);
    check(!supervisor->ready(), "concrete embedding stayed ready after ingress drain");
    auto refused = connect("/?after-closure");
    check(tcp::reply(refused.value) == std::pair<int, std::string>{503, ""},
          "concrete embedding admitted work after drain");
    check(supervisor->join() == Phase::Graceful && supervisor->join() == Phase::Graceful,
          "concrete embedding did not observe clean App exit and process reap");

    for (auto* client : {&first, &peer, &expired, &refused}) platform::close_socket(client->take());
    for (auto& writer : responders) writer.join();
    const auto captured = supervisor->telemetry();
    using Refusal = PreparedAppCounters::Refusal;
    check(captured.enabled && captured.draining && captured.accepted == 2 && captured.released == 2 &&
          !captured.prepared && !captured.queued && !captured.active && !captured.awaiting_writer &&
          captured.refused[static_cast<std::size_t>(Refusal::Expired)] == 1 &&
          captured.refused[static_cast<std::size_t>(Refusal::Draining)] == 1,
          "concrete embedding did not conserve accepted and refused credits");
}

void reviewed_shutdown(const PreparedMuxImage& app) {
    using Phase = Child::Phase;
    sockaddr_in at{};
    const auto listener = tcp::listen(at);
    std::vector<std::jthread> responders;

    const auto launch = [&] {
        return PreparedMuxProcess::start_reviewed_scoped_app(app, Clock::now() + 3s);
    };
    const auto wait_assignments = [](const Child& child, unsigned count) {
        const auto end = Clock::now() + 700ms;
        while (child.relay.assigned < count && Clock::now() < end) std::this_thread::sleep_for(1ms);
        check(child.relay.assigned == count, "reviewed shutdown request was not physically assigned");
    };
    const auto send_next = [](tcp::Fd& connection, std::string_view query) {
        const std::string request = "GET /?" + std::string(query) + " HTTP/1.1\r\nHost: localhost\r\n\r\n";
        check(::send(connection.value, request.data(), request.size(), MSG_NOSIGNAL) ==
              static_cast<ssize_t>(request.size()), "reviewed shutdown lost the exact keep-alive connection");
    };
    const auto child_reaped = [](pid_t pid) {
        siginfo_t info{};
        return ::waitid(P_PID, static_cast<id_t>(pid), &info, WEXITED | WNOHANG | WNOWAIT) < 0 && errno == ECHILD;
    };
    const auto pause = [](pid_t pid) {
        // Fault control is external to the reviewed image. Waiting for the
        // actual stop prevents the App from answering before drain onset.
        check(::kill(pid, SIGSTOP) == 0, "could not pause this owned reviewed process");
        siginfo_t info{};
        const auto until = Clock::now() + 700ms;
        while (Clock::now() < until) {
            if (::waitid(P_PID, static_cast<id_t>(pid), &info, WSTOPPED | WNOHANG | WNOWAIT) == 0 &&
                info.si_pid == pid && info.si_code == CLD_STOPPED) return;
            std::this_thread::sleep_for(1ms);
        }
        throw std::runtime_error("reviewed process did not enter its fixture stop");
    };

    // A real App without diagnostic hold behavior runs a second request
    // on the first writer connection during drain. Withhold only the
    // bodyless wire end marker. The authenticated Drain ACK proves the
    // preceding Assign was parsed before we release that same route.
    {
        Child graceful(launch());
        check(graceful.state() == Phase::Ready, "reviewed supervisor did not start ready");
        auto keep = tcp::connect(at, listener.value, "/?before-drain", graceful.mailbox, responders, 3s);
        check(tcp::reply(keep.value) == std::pair<int, std::string>{200, "reviewed:88:/?before-drain"},
              "reviewed App did not establish its initial service state");
        graceful.hold_fixture_body_end(true);
        send_next(keep, "bounded-work");
        wait_assignments(graceful, 2);
        graceful.begin_drain(Clock::now() + 2s);
        check(graceful.state() == Phase::Draining && graceful.mailbox->active() == 1,
              "reviewed drain invalidated readiness without retaining its owned request");
        auto rejected = tcp::connect(at, listener.value, "/?no-drain-admission", graceful.mailbox, responders);
        check(tcp::reply(rejected.value) == std::pair<int, std::string>{503, ""},
              "reviewed draining service accepted new work");
        const auto ack_by = Clock::now() + 700ms;
        while (!graceful.relay.drain_acked && Clock::now() < ack_by) std::this_thread::sleep_for(1ms);
        check(graceful.relay.drain_acked && graceful.relay.retired == 1 && graceful.mailbox->active() == 1,
              "Drain acknowledgement lost an already parsed in-flight assignment");
        graceful.hold_fixture_body_end(false);
        const auto live_reply = tcp::reply(keep.value);
        if (live_reply != std::pair<int, std::string>{200, "reviewed:86:/?bounded-work:640"}) {
            std::string fault = "reviewed keep-alive drain received " + std::to_string(live_reply.first) + "/" +
                live_reply.second + " (phase=" + std::to_string(static_cast<int>(graceful.state())) +
                ", retired=" + std::to_string(graceful.relay.retired.load()) + ", drain-acked=" +
                std::to_string(graceful.relay.drain_acked.load()) + ")";
            try { graceful.exited(true); }
            catch (const std::exception& detail) { fault += ": " + std::string(detail.what()); }
            throw std::runtime_error(fault);
        }
        graceful.exited(true);
        check(graceful.state() == Phase::Graceful && graceful.relay.drain_acked &&
              graceful.relay.assigned == 2 && graceful.relay.retired == 2 && child_reaped(graceful.original_pid),
              "graceful shutdown did not observe the App root's structured exit and exact process reap");
    }
    for (auto& writer : responders) writer.join();
    responders.clear();

    {
        Child stuck(launch());
        pause(stuck.original_pid);
        auto queued = tcp::connect(at, listener.value, "/?must-not-be-retried", stuck.mailbox, responders, 3s);
        wait_assignments(stuck, 1);
        // Change the operator policy while already draining. A later
        // extension attempt must not cancel a shortened hard deadline.
        stuck.begin_drain(Clock::now() + 2s);
        const auto shortened = Clock::now() + 150ms;
        stuck.begin_drain(shortened);
        stuck.begin_drain(shortened + 1s);
        auto rejected = tcp::connect(at, listener.value, "/?not-ready", stuck.mailbox, responders);
        check(tcp::reply(rejected.value) == std::pair<int, std::string>{503, ""},
              "hard drain readmitted while awaiting cooperative progress");
        check(tcp::reply(queued.value) == std::pair<int, std::string>{502, ""} && child_reaped(stuck.original_pid),
              "forced drain responded before physically reaping the noncooperating App");
        const auto elapsed = Clock::now() - shortened;
        stuck.exited(false);
        check(stuck.state() == Phase::Forced && !stuck.relay.drain_acked && stuck.relay.assigned == 1 &&
              stuck.relay.retired == 0 && elapsed >= 0ms && elapsed < 700ms,
              "hard drain was re-extended, retried committed work, or reported a clean exit");
    }
    for (auto& writer : responders) writer.join();
    responders.clear();
    {
        Child replacement(launch());
        auto first = tcp::connect(at, listener.value, "/?new-epoch", replacement.mailbox, responders);
        check(tcp::reply(first.value) == std::pair<int, std::string>{200, "reviewed:88:/?new-epoch"},
              "replacement App inherited old state or repeated a prior assignment");
        replacement.begin_drain(Clock::now() + 1s);
        replacement.exited(true);
        check(replacement.state() == Phase::Graceful && replacement.relay.assigned == 1 &&
              replacement.relay.retired == 1 && child_reaped(replacement.original_pid),
              "replacement did not authenticate, admit exactly once, then drain");
    }
    for (auto& writer : responders) writer.join();
}

void reviewed_app(const char* path, const std::array<const char*, 4>& refused) {
    // Permission is the explicit pin, not simply passing the ABI check.
    auto wrong_digest = pin(path);
    wrong_digest[0] ^= 1;
    try {
        (void)PreparedMuxImage::pin(path, wrong_digest);
        throw std::logic_error("reviewed launch accepted an unapproved image digest");
    } catch (const std::invalid_argument&) {}

    const auto profile = [](const char* candidate) {
        return ScopedAppProfileV1::verify(std::make_shared<const nvr::Image>(nvr::load(sdk_image_bytes(candidate))));
    };
    // A one-lane image is structurally eligible but must still fail the
    // child startup probe. The other SDK cases have distinct static faults.
    (void)profile(refused.back());
    const std::array<std::string_view, 3> rejection{
        "without foreign bindings", "does not match the signature", "scheduler operation",
    };
    for (std::size_t i = 0; i < refused.size(); ++i) {
        const auto* candidate = refused[i];
        if (i < rejection.size()) {
            try {
                (void)profile(candidate);
                throw std::logic_error("incompatible image passed reviewed App preflight");
            } catch (const std::exception& e) {
                if (std::string_view(e.what()).find(rejection[i]) == std::string_view::npos)
                    throw std::runtime_error("unexpected reviewed App diagnostic for " + std::string(candidate) + ": " + e.what());
            }
        }
        const auto image = PreparedMuxImage::pin(candidate, pin(candidate));
        try {
            (void)PreparedScopedSupervisor::prepare(image, {.startup_timeout = 3s});
            throw std::logic_error("reviewed embedding admitted an incompatible image or startup contract");
        } catch (const std::runtime_error& e) {
            check(std::string_view(e.what()).find("authenticate") != std::string_view::npos,
                  "reviewed role failed after becoming ready instead of refusing at startup");
        }
    }

    const auto app = PreparedMuxImage::pin(path, pin(path));
    Child child(PreparedMuxProcess::start_reviewed_scoped_app(app, Clock::now() + 3s));
    sockaddr_in at{};
    const auto listener = tcp::listen(at);
    std::vector<std::jthread> responders;
    auto keep = tcp::connect(at, listener.value, "/?hold-worker", child.mailbox, responders);
    check(tcp::reply(keep.value) == std::pair<int, std::string>{200, "reviewed:88:/?hold-worker"},
          "reviewed role incorrectly interpreted an ordinary URL as a fixture hold");
    const auto send = [&](std::string_view target, int total, std::string_view suffix = {}) {
        const std::string head = "GET " + std::string(target) + " HTTP/1.1\r\nHost: localhost\r\n\r\n";
        check(::send(keep.value, head.data(), head.size(), MSG_NOSIGNAL) == static_cast<ssize_t>(head.size()),
              "reviewed App did not keep its HTTP connection");
        check(tcp::reply(keep.value) ==
              std::pair<int, std::string>{200, "reviewed:" + std::to_string(total) + ":" + std::string(target) + std::string(suffix)},
              "reviewed role lost the app's own state or treated a URL as host control");
    };
    send("/?observe-held", 86);
    send("/?external-hold", 84);
    // A real descendant loop takes at least one block per iteration.
    // Twenty independent scopes each finish beneath the 4096 budget
    // although their combined work necessarily exceeds it.
    for (int i = 0; i < 20; ++i) send("/?bounded-work", 82 - 2 * i, ":640");
    constexpr std::string_view checkpoint = "GET /?soft-response HTTP/1.1\r\nHost: localhost\r\n\r\n";
    check(::send(keep.value, checkpoint.data(), checkpoint.size(), MSG_NOSIGNAL) ==
          static_cast<ssize_t>(checkpoint.size()), "could not send soft response admission test");
    const auto withheld = tcp::reply(keep.value);
    if (withheld != std::pair<int, std::string>{503, ""})
        throw std::runtime_error("soft response checkpoint exposed staged success or killed the child: " +
                                 std::to_string(withheld.first) + "/" + withheld.second);
    send("/?after-soft", 42);
    check(child.relay.renewed >= 1 && ::kill(child.original_pid, 0) == 0,
          "reviewed App silently rolled to a new process");
    child.exited(true);
    platform::close_socket(keep.take());
    for (auto& responder : responders) responder.join();
    check(child.relay.drain_acked && child.relay.assigned == 25 && child.relay.retired == 25 &&
          child.mailbox->active() == 0 && ::waitpid(child.original_pid, nullptr, WNOHANG) == -1 && errno == ECHILD,
          "reviewed App did not retire credits and reap");

    const auto fails_and_reaps = [&](std::string_view target) {
        Child limited(PreparedMuxProcess::start_reviewed_scoped_app(app, Clock::now() + 3s));
        {
            auto excessive = tcp::connect(at, listener.value, target, limited.mailbox, responders);
            check(tcp::reply(excessive.value) == std::pair<int, std::string>{502, ""} &&
                  ::waitpid(limited.original_pid, nullptr, WNOHANG) == -1 && errno == ECHILD,
                  "hard work or cleanup limit exposed a staged success or unreaped failure");
        }
        limited.exited(false);
    };
    fails_and_reaps("/?over-budget");
    fails_and_reaps("/?soft-ignore");
    reviewed_shutdown(app);
    reviewed_concrete_embedding(app);
}

int main(int argc, char** argv) {
    try {
        if (argc == 6 && std::string_view(argv[1]) == PreparedMuxProcess::command &&
            std::string_view(argv[5]) == PreparedMuxProcess::reviewed_scoped_role) {
            return run_prepared_reviewed_scoped_app(argc, argv, [](int fd, ScopedAppProfileV1 program,
                                                                 std::size_t limit) -> std::unique_ptr<PreparedScopedFixture> {
                return std::make_unique<testing::PreparedScopedWorker>(fd, std::move(program), limit);
            });
        }
        if (argc >= 2 && std::string_view(argv[1]) == PreparedMuxProcess::command)
            return run_prepared_scoped_fixture(argc, argv, [](int fd, std::shared_ptr<const nvr::Image> program,
                                                            std::size_t requests) -> std::unique_ptr<PreparedScopedFixture> {
                return std::make_unique<testing::PreparedScopedWorker>(fd, std::move(program), requests);
            });
        check(argc == 8, "expected dynamic and serial Apps, installed host, and four reviewed App cases");
        if (!PreparedMuxProcess::spawn_supported()) {
            std::cout << "prepared scope fixture unavailable with this kernel build\n";
            return 0;
        }
        auto good = PreparedMuxImage::pin(argv[1], pin(argv[1]));
        auto wrong_profile = PreparedMuxImage::pin(argv[2], pin(argv[2]));
        const std::array<std::pair<const char*, const PreparedMuxImage*>, 2> forbidden{{
            {"/proc/self/exe", &wrong_profile}, {argv[3], &good},
        }};
        for (const auto& [exe, image] : forbidden) {
            try {
                (void)PreparedMuxProcess::start_scoped_fixture(exe, *image, MuxClock::anchor_count, Clock::now() + 3s);
                throw std::logic_error("wrong image or installed host accepted the internal scoped fixture profile");
            } catch (const std::runtime_error& e) {
                check(std::string_view(e.what()).find("authenticate") != std::string_view::npos,
                      "unexpected error while rejecting wrong scoped profile");
            }
        }
        succeeds(good);
        overload_recovers(good);
        closes_idle(good);
        supervisor_owns_graceful_eof(good);
        rejects_old_bank(good);
        crashes(good);
        reviewed_app(argv[4], {argv[2], argv[5], argv[6], argv[7]});
        testing::prepared_detached_receipt_matrix<Child>(good);
        return 0;
    } catch (const std::exception& e) {
        std::cerr << e.what() << '\n';
        return 1;
    }
}
