#include "prepared_scoped_fixture.hpp"
#include "prepared_scoped_relay.hpp"
#include "http_writer_mailbox_fixture.hpp"
#include "prepared_scoped_permits_matrix.hpp"
#include "util/sha256.hpp"

#include <csignal>
#include <fstream>
#include <iostream>
#include <sys/wait.h>

using namespace neura;
using namespace neura::server;
using namespace neura::server::worker;
using namespace std::chrono_literals;
namespace tcp = neura::testing::http_writer_fixture;

void check(bool ok, const char* message) {
    if (!ok) throw std::runtime_error(message);
}

ImageDigest pin(const char* image) {
    std::ifstream file(image, std::ios::binary);
    check(static_cast<bool>(file), "missing prepared scoped SDK image");
    const std::vector<std::uint8_t> bytes((std::istreambuf_iterator<char>(file)), std::istreambuf_iterator<char>{});
    util::Sha256 digest;
    digest.update(bytes);
    return digest.finish();
}

class Child {
public:
    explicit Child(const PreparedMuxImage& image)
        : process(PreparedMuxProcess::start_scoped_fixture("/proc/self/exe", image, MuxClock::anchor_count, Clock::now() + 3s)),
          original_pid(process.pid()),
          mailbox(std::make_shared<HttpWriterMailbox>(3, 1024, 1024, credits())),
          anchors(process.receive_anchors(Clock::now() + 2s)), anchor_received(MuxClock::now().value()),
          relay(process.release_socket(), mailbox, anchors, anchor_received),
          reactor([&] {
              try {
                  relay.run(Clock::now() + 24s);
              } catch (...) {
                  failure = std::current_exception();
                  try {
                      (void)process.reap_until(Clock::now() + 100ms);
                  } catch (...) {}
                  process.terminate(); // Only physical death authorizes credit release.
                  relay.fail_physical();
              }
          }) {}

    void exited(bool graceful) {
        if (graceful) relay.begin_drain();
        reactor.join();
        if (graceful) {
            if (failure) std::rethrow_exception(failure);
            check(process.reap_until(Clock::now() + 2s), "bounded scoped worker did not drain and exit cleanly");
        } else check(failure != nullptr && process.pid() < 0, "scoped worker loss was not confirmed before HTTP recovery");
    }

    PreparedMuxProcess process;
    const pid_t original_pid;
    std::shared_ptr<HttpWriterMailbox> mailbox;
    MuxClock::Anchors anchors;
    const std::uint64_t anchor_received;
    testing::PreparedScopedRelay relay;
    std::exception_ptr failure{};
    std::jthread reactor;

private:
    static nvm::ResourceBudget credits() {
        nvm::ResourceAmounts cap{};
        cap[static_cast<std::size_t>(nvm::RetainedResource::QueuedWork)] = 3;
        cap[static_cast<std::size_t>(nvm::RetainedResource::ManagedBytes)] = 3 * 2048;
        return nvm::ResourceBudget(cap);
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
    Child child(image);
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

int main(int argc, char** argv) {
    try {
        if (argc >= 2 && std::string_view(argv[1]) == PreparedMuxProcess::command)
            return run_prepared_scoped_fixture(argc, argv, [](int fd, std::shared_ptr<const nvr::Image> program,
                                                            std::size_t requests) -> std::unique_ptr<PreparedScopedFixture> {
                return std::make_unique<testing::PreparedScopedWorker>(fd, std::move(program), requests);
            });
        check(argc == 4, "expected dynamic App image, serial App image and installed host");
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
        closes_idle(good);
        supervisor_owns_graceful_eof(good);
        rejects_old_bank(good);
        crashes(good);
        testing::prepared_detached_receipt_matrix<Child>(good);
        return 0;
    } catch (const std::exception& e) {
        std::cerr << e.what() << '\n';
        return 1;
    }
}
