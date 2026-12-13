#include "prepared_scoped_fixture.hpp"
#include "http_writer_mailbox_fixture.hpp"
#include "util/sha256.hpp"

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
    Child(const PreparedMuxImage& image, std::size_t requests)
        : process(PreparedMuxProcess::start_scoped_fixture("/proc/self/exe", image, requests, Clock::now() + 3s)),
          original_pid(process.pid()),
          mailbox(std::make_shared<HttpWriterMailbox>(3, 1024, 1024, credits())),
          anchors(process.receive_anchors(Clock::now() + 2s)), anchor_received(MuxClock::now().value()),
          relay(process.release_socket(), mailbox, anchors, limits, anchor_received),
          reactor([&] {
              try {
                  relay.run(Clock::now() + 6s);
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
    tcp::Relay relay;
    std::exception_ptr failure{};
    std::jthread reactor;

private:
    static nvm::ResourceBudget credits() {
        nvm::ResourceAmounts cap{};
        cap[static_cast<std::size_t>(nvm::RetainedResource::QueuedWork)] = 3;
        cap[static_cast<std::size_t>(nvm::RetainedResource::ManagedBytes)] = 3 * 2048;
        return nvm::ResourceBudget(cap);
    }

    static constexpr MuxLimits limits{3, 2048, 6144, 8, 24, 2, 1024};
};

void succeeds(const PreparedMuxImage& image) {
    Child child(image, 6);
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
        {
            auto r = req("/?peer");
            check(tcp::reply(r.value) == std::pair<int, std::string>{200, "peer:12"},
                  "other scope could not progress using the same isolated heap");
        }
        check(tcp::reply(held.value).first == 504, "worker hold exceeded the original HTTP deadline");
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
    child.exited(true);
    platform::close_socket(keepalive.take());
    for (auto& responder : responders) responder.join();
    check(child.relay.assigned == 6 && child.relay.retired == 6 && child.mailbox->active() == 0,
          "bounded worker session leaked physical credits");
    check(::waitpid(actual, nullptr, WNOHANG) == -1 && errno == ECHILD, "worker child not reaped");
}

void closes_idle(const PreparedMuxImage& image) {
    auto process = PreparedMuxProcess::start_scoped_fixture("/proc/self/exe", image, 8, Clock::now() + 3s);
    (void)process.receive_anchors(Clock::now() + 2s);
    const auto pid = process.pid();
    platform::close_socket(process.release_socket());
    check(process.reap_until(Clock::now() + 2s) && ::waitpid(pid, nullptr, WNOHANG) == -1 && errno == ECHILD,
          "scoped fixture did not drain and reap on idle supervisor close");
}

void crashes(const PreparedMuxImage& image) {
    Child child(image, 2);
    sockaddr_in at{};
    const auto listener = tcp::listen(at);
    std::vector<std::jthread> responders;
    {
        auto held = tcp::connect(at, listener.value, "/?hold-worker", child.mailbox, responders);
        auto trigger = tcp::connect(at, listener.value, "/?trap", child.mailbox, responders);
        check(tcp::reply(trigger.value).first == 502, "trapped scoped worker published a staged HTTP success");
        check(tcp::reply(held.value).first == 502, "loss of whole worker did not fail its independent owned HTTP scope");
    }
    child.exited(false);
    Child replacement(image, 1);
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
                (void)PreparedMuxProcess::start_scoped_fixture(exe, *image, 1, Clock::now() + 3s);
                throw std::logic_error("wrong image or installed host accepted the internal scoped fixture profile");
            } catch (const std::runtime_error& e) {
                check(std::string_view(e.what()).find("authenticate") != std::string_view::npos,
                      "unexpected error while rejecting wrong scoped profile");
            }
        }
        succeeds(good);
        closes_idle(good);
        crashes(good);
        return 0;
    } catch (const std::exception& e) {
        std::cerr << e.what() << '\n';
        return 1;
    }
}
