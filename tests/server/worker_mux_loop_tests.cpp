#include "server/worker_mux_loop.hpp"
#include "worker_mux_fixture.hpp"

#include <csignal>
#include <cstdlib>
#include <iostream>
#include <spawn.h>
#include <sys/wait.h>
#include <thread>
#include <unistd.h>

namespace {
using namespace neura;
using namespace server::worker;
using namespace neura::testing::worker_mux_fixture;
using namespace std::chrono_literals;

constexpr D host = D::HostToWorker, worker = D::WorkerToHost;
constexpr MuxLimits limits{3, 1024, 3072, 8, 24, 2, 16};
constexpr int worker_fd = 197;

struct Child {
    pid_t pid = -1;
    explicit Child(const char* program, int socket, bool malformed) {
        posix_spawn_file_actions_t actions;
        auto err = ::posix_spawn_file_actions_init(&actions);
        if (err) throw std::system_error(err, std::generic_category(), "worker spawn setup");
        err = ::posix_spawn_file_actions_adddup2(&actions, socket, worker_fd);
        const char* argv[] = {program, malformed ? "--expect-malformed" : "--drain-worker", nullptr};
        // The child does not inherit ambient environment credentials.
        char disable_lsan[] = "ASAN_OPTIONS=detect_leaks=0";
        const auto* asan = std::getenv("ASAN_OPTIONS");
        char* env[] = {asan && std::string_view(asan) == "detect_leaks=0" ? disable_lsan : nullptr, nullptr};
        if (!err) err = ::posix_spawn(&pid, program, &actions, nullptr, const_cast<char**>(argv), env);
        ::posix_spawn_file_actions_destroy(&actions);
        if (err) throw std::system_error(err, std::generic_category(), "exec isolated test worker");
    }
    Child(const Child&) = delete;
    Child& operator=(const Child&) = delete;
    ~Child() {
        if (pid > 0) {
            (void)::kill(pid, SIGKILL);
            while (::waitpid(pid, nullptr, 0) < 0 && errno == EINTR) {}
        }
    }
    void finish() {
        const auto deadline = Clock::now() + 6s;
        while (Clock::now() < deadline) {
            int status = 0;
            const auto waited = ::waitpid(pid, &status, WNOHANG);
            if (waited == pid) {
                pid = -1;
                check(WIFEXITED(status) && WEXITSTATUS(status) == 0, "local worker failed its shutdown checks");
                return;
            }
            if (waited < 0 && errno != EINTR) {
                // No longer a reapable child. Do not signal a reused pid.
                pid = -1;
                throw std::runtime_error("local worker wait failed");
            }
            std::this_thread::sleep_for(1ms);
        }
        throw std::runtime_error("local worker did not stop");
    }
};

struct Pair {
    std::array<int, 2> fd;
    Pair() {
        std::error_code error;
        fd = platform::socket_pair(error);
        if (error) throw std::system_error(error, "worker test socketpair");
    }
    ~Pair() { for (int value : fd) if (value >= 0) platform::close_socket(value); }
    int take(std::size_t index) { return std::exchange(fd[index], -1); }
};

class Host {
public:
    WorkerMuxSocket socket;

    explicit Host(int descriptor) : socket(descriptor, PeerRole::Host, limits, 1024, 7) {}

    void send(MuxKey key, std::uint64_t sequence, K kind, std::span<const std::uint8_t> body = {}) {
        check(socket.queue({key, host, sequence, kind, body}) == R::Accepted, "host packet was not admitted");
        while (socket.writing()) pump();
    }
    Frame take(MuxKey key, K kind) {
        for (;;) {
            auto& queue = frames_.at(key.slot);
            if (!queue.empty()) {
                auto [seen, frame] = std::move(queue.front());
                queue.pop_front();
                check(seen == key && frame.kind == kind, "response reached the wrong stream or order");
                return frame;
            }
            pump();
        }
    }

private:
    void pump() {
        using Io = MuxIo;
        check(Clock::now() < deadline_, "timed out waiting for worker process traffic");
        const auto write = socket.write_once();
        if (write == Io::Closed || write == Io::Protocol || write == Io::Error)
            throw std::runtime_error("write to worker process failed");
        const auto read = socket.read_once();
        if (read == Io::Closed || read == Io::Protocol || read == Io::Error)
            throw std::runtime_error("read from worker process failed");
        if (const auto key = socket.received()) {
            auto value = socket.pop(*key);
            check(value.has_value(), "worker packet not queued");
            frames_.at(key->slot).emplace_back(*key, std::move(*value));
        }
        if ((read == Io::WouldBlock || read == Io::Backpressure) && (write == Io::WouldBlock || write == Io::Idle)) {
            pollfd fd{socket.descriptor(), static_cast<short>(POLLIN | (socket.writing() ? POLLOUT : 0)), 0};
            (void)::poll(&fd, 1, 10);
        }
    }

    const Clock::time_point deadline_ = Clock::now() + 5s;
    std::array<std::deque<std::pair<MuxKey, Frame>>, 3> frames_;
};

int worker_main(bool malformed) {
    auto fixture = scoped_image();
    fixture.imports[0].name = std::string(WorkerMuxLoop::input_service);
    auto image = std::make_shared<const nvr::Image>(nvr::load(nvr::encode(fixture)));
    WorkerMuxLoop loop(worker_fd, limits, 1024, 5, image, 2);
    const auto outcome = loop.run(Clock::now() + 8s);
    if (malformed) {
        check(outcome.reason == WorkerMuxLoop::Stop::Broken && outcome.admitted == 1 &&
              outcome.abandoned == 1 && !outcome.cleaned, "worker did not cancel the parked execution on malformed input");
    } else {
        check(outcome.reason == WorkerMuxLoop::Stop::Drained && outcome.admitted == 2 &&
              outcome.rejected == 1 && outcome.cleaned == 3 && !outcome.abandoned && outcome.wakeups > 0, "worker drain stranded a request");
    }
    return 0;
}

void existing_calls(Host& endpoint, MuxKey key) {
    for (std::uint32_t id = 1; id <= 2; ++id) {
        auto frame = endpoint.take(key, K::Call);
        const auto bytes = std::span(frame.body);
        check(bytes.size() == 8 && mux::read_le(bytes.first(4)) == id &&
              mux::read_le(bytes.subspan(4)) == WorkerMuxLoop::input_operation,
              "worker's scoped calls did not overlap with matching IDs and operation");
    }
}

void verify_response(Host& endpoint, MuxKey key, unsigned status, std::optional<unsigned> answer = {}) {
    const auto head = decode_head(endpoint.take(key, K::Head).body);
    check(head && head->status == status && head->body_length == (answer ? 4 : 0), "wrong worker response");
    if (answer) {
        const auto response = endpoint.take(key, K::BodyChunk);
        check(response.body.size() == 4 && mux::read_le(response.body) == *answer, "scoped response used another stream's input");
    }
    endpoint.take(key, K::BodyEnd);
    endpoint.take(key, K::Done);
    check(endpoint.socket.retire(key), "host could not retire terminal stream");
}

void drained_process(const char* program) {
    Pair pair;
    Child child(program, pair.fd[1], false);
    platform::close_socket(pair.take(1));
    Host endpoint(pair.take(0));
    constexpr MuxKey a{0, 1}, b{1, 1}, refused{2, 1};
    for (auto key : {a, b, refused}) {
        endpoint.send(key, 0, K::Assign, assign("local worker request"));
        endpoint.send(key, 1, K::BodyEnd);
    }
    existing_calls(endpoint, a);
    existing_calls(endpoint, b);
    verify_response(endpoint, refused, 503);
    endpoint.send(b, 2, K::Return, call(2, 40, true));
    endpoint.send(b, 3, K::Return, call(1, 70, true));
    verify_response(endpoint, b, 200, 70 | (40 << 8));
    endpoint.send(a, 2, K::Cancel);
    // Physical host work is already issued. The worker keeps the slot and
    // drops these results locally instead of freeing/reusing it prematurely.
    endpoint.send(a, 3, K::Return, call(1, 99, true));
    endpoint.send(a, 4, K::Return, call(2, 98, true));
    verify_response(endpoint, a, 499);
    child.finish();
}

void rejected_process(const char* program, bool unsupported_deadline) {
    Pair pair;
    Child child(program, pair.fd[1], true);
    platform::close_socket(pair.take(1));
    Host endpoint(pair.take(0));
    constexpr MuxKey key{0, 1};
    endpoint.send(key, 0, K::Assign, assign("parked worker"));
    endpoint.send(key, 1, K::BodyEnd);
    existing_calls(endpoint, key);
    if (unsupported_deadline) {
        auto request = *decode_assign(assign("unsupported deadline"));
        request.deadline = 1;
        // A valid envelope is still outside this narrow worker profile.
        const auto frame = encode_mux({{1, 1}, host, 0, K::Assign, encode_assign(request)});
        check(::send(endpoint.socket.descriptor(), frame.data(), frame.size(), MSG_DONTWAIT | MSG_NOSIGNAL) ==
              static_cast<ssize_t>(frame.size()), "failed to send unsupported option fixture");
    } else {
        const auto frame = encode_mux({key, worker, 2, K::Done, {}});
        check(::send(endpoint.socket.descriptor(), frame.data(), frame.size(), MSG_DONTWAIT | MSG_NOSIGNAL) ==
              static_cast<ssize_t>(frame.size()), "failed to send invalid direction fixture");
    }
    child.finish();
}

} // namespace

int main(int argc, char** argv) {
    try {
        if (argc == 2) {
            const std::string_view option(argv[1]);
            if (option == "--expect-malformed" || option == "--drain-worker")
                return worker_main(option == "--expect-malformed");
            return 1;
        }
        drained_process(argv[0]);
        rejected_process(argv[0], false);
        rejected_process(argv[0], true);
    } catch (const std::exception& error) {
        std::cerr << "FAIL: " << error.what() << "\n";
        return 1;
    }
    std::cout << "multiplexed worker process checks passed\n";
}
