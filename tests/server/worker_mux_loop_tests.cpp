#include "server/worker_mux_loop.hpp"
#include "server/prepared_mux_worker.hpp"
#include "server/prepared_mux_supervisor.hpp"
#include "server/prepared_credited_ingress.hpp"
#include "project/lock.hpp"
#include "util/sha256.hpp"
#include "worker_mux_fixture.hpp"
#include "http_writer_mailbox_fixture.hpp"

#include <csignal>
#include <cstdlib>
#include <fstream>
#include <iostream>
#include <iterator>
#include <numeric>
#include <spawn.h>
#include <sys/wait.h>
#include <sys/mman.h>
#include <thread>
#include <unistd.h>

namespace {
using namespace neura;
using namespace server::worker;
using server::BodylessAppExchange;
using server::NativeAppResponseGate;
using server::HttpWriterMailbox;
namespace HttpFixture = neura::testing::http_writer_fixture;
using namespace neura::testing::worker_mux_fixture;
using namespace std::chrono_literals;

constexpr D host = D::HostToWorker, worker = D::WorkerToHost;
constexpr MuxLimits limits{3, 1024, 3072, 8, 24, 2, 16};
constexpr int worker_fd = 197, native_gate_ack_fd = 198;

struct Child {
    pid_t pid = -1;
    Child(const char* program, int socket, const char* mode, const char* image = nullptr, int ack = -1) {
        if (ack >= 0 && (ack == worker_fd || socket == native_gate_ack_fd || socket == ack))
            throw std::invalid_argument("native fixture descriptor roles collide");
        posix_spawn_file_actions_t actions;
        auto err = ::posix_spawn_file_actions_init(&actions);
        if (err) throw std::system_error(err, std::generic_category(), "worker spawn setup");
        err = ::posix_spawn_file_actions_adddup2(&actions, socket, worker_fd);
        if (!err && ack >= 0) err = ::posix_spawn_file_actions_adddup2(&actions, ack, native_gate_ack_fd);
        const char* argv[] = {program, mode, image, nullptr};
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
    ~Child() { abort(); }
    void abort() {
        if (pid > 0) {
            (void)::kill(pid, SIGKILL);
            while (::waitpid(pid, nullptr, 0) < 0 && errno == EINTR) {}
            pid = -1;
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

    explicit Host(int descriptor, MuxLimits bounds = limits) : socket(descriptor, PeerRole::Host, bounds, 1024, 7) {}

    void send(MuxKey key, std::uint64_t sequence, K kind, std::span<const std::uint8_t> body = {},
              std::optional<MuxDeadline> deadline = {}) {
        check(socket.queue({key, host, sequence, kind, body, deadline}) == R::Accepted, "host packet was not admitted");
        flush();
    }
    void flush() { while (socket.writing()) pump(); }

    // These negative cases deliberately cause the peer to exit as soon as
    // the final byte arrives. A duplex pump could read the expected EOF
    // immediately after its final write and mistake it for a positive-path
    // failure. The caller must independently check the rejection and EOF.
    void send_expected_rejection(MuxKey key, std::uint64_t sequence, K kind,
                                 std::span<const std::uint8_t> body = {},
                                 std::optional<MuxDeadline> deadline = {}) {
        check(!socket.writing() && !buffered(key) &&
              socket.queue({key, host, sequence, kind, body, deadline}) == R::Accepted,
              "deliberate reject packet was not admitted on an empty sender");
        while (socket.writing()) {
            check(Clock::now() < deadline_, "timed out writing the deliberate reject packet");
            switch (socket.write_once()) {
            case MuxIo::Progress:
            case MuxIo::Retry:
                break;
            case MuxIo::WouldBlock: {
                pollfd fd{socket.descriptor(), POLLOUT, 0};
                const auto ready = ::poll(&fd, 1, 10);
                check((ready >= 0 || errno == EINTR) && !(fd.revents & (POLLERR | POLLHUP | POLLNVAL)),
                      "worker closed or errored before the reject packet was delivered");
                break;
            }
            default:
                throw std::runtime_error("failed to deliver the complete deliberate reject packet");
            }
        }
    }
    bool buffered(MuxKey key) const {
        return std::ranges::any_of(frames_.at(key.slot), [&](const auto& item) { return item.first == key; });
    }

    // Observe the discarded old completion at the receiving controller,
    // not just the sender's generation guard.
    void send_retired_completion(MuxKey key, std::uint64_t sequence, std::span<const std::uint8_t> body) {
        send_retired(key, sequence, K::Return, body);
    }
    void send_retired(MuxKey key, std::uint64_t sequence, K kind, std::span<const std::uint8_t> body) {
        check(socket.queue({key, host, sequence, kind, body}) == R::Stale,
              "sender accepted a retired operation");
        const auto wire = encode_mux({key, host, sequence, kind, body});
        check(!wire.empty() && !socket.writing(), "could not stage delayed completion fixture");
        std::size_t offset = 0;
        while (offset < wire.size()) {
            check(Clock::now() < deadline_, "retired completion fixture timed out");
            const auto count = ::send(socket.descriptor(), wire.data() + offset, wire.size() - offset,
                                      MSG_DONTWAIT | MSG_NOSIGNAL);
            if (count > 0) offset += static_cast<std::size_t>(count);
            else {
                check(count < 0 && (errno == EAGAIN || errno == EWOULDBLOCK || errno == EINTR),
                      "could not exercise late transport completion");
                pump();
            }
        }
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

int worker_main(bool malformed, bool timed = false) {
    auto fixture = scoped_image();
    fixture.imports[0].name = std::string(WorkerMuxLoop::input_service);
    auto image = std::make_shared<const nvr::Image>(nvr::load(nvr::encode(fixture)));
    WorkerMuxLoop loop(worker_fd, limits, 1024, 5, image, 2, WorkerMuxLoop::Profile::Numeric,
                       timed ? WorkerMuxLoop::Deadlines::Conservative : WorkerMuxLoop::Deadlines::Untimed);
    const auto outcome = loop.run(Clock::now() + 8s);
    if (malformed) {
        check(outcome.reason == WorkerMuxLoop::Stop::Broken && outcome.admitted == 1 &&
              outcome.abandoned == 1 && !outcome.cleaned, "worker did not cancel the parked execution on malformed input");
    } else if (timed) {
        check(outcome.reason == WorkerMuxLoop::Stop::Drained && outcome.admitted == 2 &&
              outcome.expired == 1 && outcome.cleaned == 2 && !outcome.abandoned,
              "timed worker did not drain both physical call streams");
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
    Child child(program, pair.fd[1], "--drain-worker");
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
    Child child(program, pair.fd[1], "--expect-malformed");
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

std::shared_ptr<const nvr::Image> file_image(const char* path) {
    std::ifstream stream(path, std::ios::binary);
    if (!stream) throw std::runtime_error("could not read compiled App image");
    const std::vector<std::uint8_t> bytes{std::istreambuf_iterator<char>(stream), {}};
    return std::make_shared<const nvr::Image>(nvr::load(bytes));
}

constexpr MuxLimits app_limits{3, 2048, 6144, 8, 24, 2, 1024};

int app_worker(const char* image, bool timed, bool mailbox = false, bool native = false) {
    auto gate = native ? std::make_shared<NativeAppResponseGate>(2) : nullptr;
    WorkerMuxLoop loop(worker_fd, app_limits, 1024, 5, file_image(image), mailbox ? 3 : timed ? 1 : 2,
                       WorkerMuxLoop::Profile::BodylessApp,
                       timed ? WorkerMuxLoop::Deadlines::Conservative : WorkerMuxLoop::Deadlines::Untimed, gate);
    const auto outcome = loop.run(Clock::now() + 8s);
    if (gate) check(gate->forwarded() == (timed ? 1u : 2u) && !gate->outstanding(),
                    "native response socket was not drained exactly once per admitted App");
    if (mailbox) {
        check(outcome.reason == WorkerMuxLoop::Stop::Drained && outcome.admitted == 3 && outcome.cleaned == 3 &&
              outcome.expired >= 1 && !outcome.abandoned, "live mailbox worker did not drain physical requests");
    } else {
        check(outcome.reason == WorkerMuxLoop::Stop::Drained && outcome.admitted == (timed ? 1u : 2u) &&
              outcome.expired == (timed ? 1u : 0u) && outcome.cleaned == 2 && !outcome.abandoned,
              "SDK App worker did not drain");
    }
    return 0;
}

nvm::ServerRequest get(std::string id, std::string target) {
    nvm::ServerRequest request;
    request.request_id = std::move(id);
    request.method = "GET";
    request.target = std::move(target);
    request.peer = "127.0.0.1";
    request.scheme = "http";
    request.headers = {{"host", "127.0.0.1"}};
    return request;
}

void app_profile_boundaries(const char* path) {
    auto request = get("gated", "/?bounds");
    check(BodylessAppExchange::supported(request), "valid bodyless descriptor refused");
    request.headers.emplace_back("Authorization", "explicit fixture credential");
    check(!BodylessAppExchange::supported(request), "credentialed assignment was admitted");
    request.headers.pop_back();
    request.deadline = 1;
    check(!BodylessAppExchange::supported(request), "unsupported ordinary HTTP deadline was admitted");
    request.deadline = 0;
    request.body_length = 1;
    check(!BodylessAppExchange::supported(request), "request body was admitted");
    request.body_length = 0;
    auto exchange = std::make_shared<BodylessAppExchange>(request, 8, 64);
    check(exchange->respond(200, {}, "x", false) == nvm::host_error::unsupported,
          "streaming response appeared supported");
    check(exchange->respond(200, {{"Content-Length", "8"}}, "x", true) == nvm::host_error::invalid_input &&
          exchange->respond(200, {}, "ninebytes", true) == nvm::host_error::too_large &&
          !exchange->take_response(), "unsupported framing or overflow was staged");
    auto image = *file_image(path);
    image.imports[0].name = "neura.net.fixture";
    bool refused = false;
    try {
        (void)BodylessAppExchange::providers(image, exchange);
    } catch (const nvm::BindError&) {
        refused = true;
    }
    check(refused, "network capability was bound");
}

void app_provider_ownership(const char* image_path) {
    const auto image = file_image(image_path);
    auto left = std::make_shared<BodylessAppExchange>(get("provider-a", "/?left"), 512, 512);
    auto right = std::make_shared<BodylessAppExchange>(get("provider-b", "/?right"), 512, 512);
    const auto a = BodylessAppExchange::providers(*image, left);
    const auto b = BodylessAppExchange::providers(*image, right);
    const auto select = [](const auto& list) -> server::AsyncRequestService& {
        for (const auto& provider : list)
            if (provider->signature().name == "neura.http.server.next") return *provider;
        throw std::logic_error("SDK App lacks its actual Next provider");
    };
    auto& first = select(a);
    auto& second = select(b);
    bool duplicate_refused = false;
    try { (void)BodylessAppExchange::providers(*image, left); }
    catch (const std::invalid_argument&) { duplicate_refused = true; }
    check(duplicate_refused, "a second execution could install live providers for another App's exchange");

    bool foreign_refused = false, foreign_exchange_refused = false;
    std::jthread nonowner([&] {
        try { (void)first.begin_async({}, std::make_shared<server::RequestReadiness>()); }
        catch (const std::logic_error&) { foreign_refused = true; }
        try { (void)right->next(); }
        catch (const std::logic_error&) { foreign_exchange_refused = true; }
    });
    nonowner.join();
    check(foreign_refused && foreign_exchange_refused,
          "foreign provider invocation entered App exchange state");

    const auto next = [](server::AsyncRequestService& provider) {
        return std::get<nvm::HostCompletion>(provider.begin_async({}, std::make_shared<server::RequestReadiness>()));
    };
    const auto right_out = next(second), left_out = next(first);
    check(right_out.success && left_out.success && right_out.value.elements.at(3).bytes == "/?right" &&
          left_out.value.elements.at(3).bytes == "/?left" && !next(first).success && !next(second).success,
          "refused or duplicate provider invocation consumed input or confused legacy App ownership");
}

void app_process(const char* program, const char* image, bool native = false) {
    app_profile_boundaries(image);
    Pair pair;
    Child child(program, pair.fd[1], native ? "--native-bodyless-app" : "--bodyless-app", image);
    platform::close_socket(pair.take(1));
    Host endpoint(pair.take(0));
    constexpr MuxKey a{0, 1}, b{1, 1};
    endpoint.send(a, 0, K::Assign, encode_assign(get("app-alpha", "/?alpha")));
    endpoint.send(b, 0, K::Assign, encode_assign(get("app-beta", "/?beta")));
    endpoint.send(a, 1, K::BodyEnd);
    endpoint.send(b, 1, K::BodyEnd);
    for (const auto& [key, expected] : std::array{std::pair{a, "/alpha"}, std::pair{b, "/beta"}}) {
        const auto head = decode_head(endpoint.take(key, K::Head).body);
        const auto body = endpoint.take(key, K::BodyChunk).body;
        check(head && head->status == 200 && head->body_length == static_cast<std::int64_t>(body.size()) &&
              head->headers == nvm::HeaderPairs{{"Content-Type", "text/plain; charset=utf-8"}} &&
              std::string(body.begin(), body.end()) == expected, "SDK App body or headers crossed request state");
        endpoint.take(key, K::BodyEnd);
        endpoint.take(key, K::Done);
        check(endpoint.socket.retire(key), "SDK App stream did not retire");
        std::cout << expected << "\n";
    }
    child.finish();
}

std::uint64_t stamp() {
    const auto now = MuxClock::now();
    check(now && *now > 1, "could not read a valid local monotonic clock");
    return *now;
}

MuxClock::Anchors read_anchor(int descriptor) {
    std::array<std::uint8_t, MuxClock::anchor_size> bytes{};
    const auto end = Clock::now() + 3s;
    std::size_t read = 0;
    while (read < bytes.size() && Clock::now() < end) {
        const auto n = ::recv(descriptor, bytes.data() + read, bytes.size() - read, MSG_DONTWAIT);
        if (n > 0) read += static_cast<std::size_t>(n);
        else {
            check(n < 0 && (errno == EAGAIN || errno == EINTR || errno == EWOULDBLOCK), "anchor stream ended");
            pollfd fd{descriptor, POLLIN, 0};
            (void)::poll(&fd, 1, 10);
        }
    }
    const auto anchors = MuxClock::decode_anchor(std::span(bytes).first(read));
    check(anchors.has_value(), "worker did not send a valid anchor grant");
    return *anchors;
}

MuxDeadline expiry(std::uint64_t token, std::uint64_t due) {
    const auto bound = MuxClock::remaining(token, due);
    check(bound.has_value(), "host could not grant remaining time inside policy");
    return *bound;
}

void validate_timebase() {
    Pair pair;
    const auto now = stamp();
    const auto local = MuxClock::self();
    const MuxDeadline monotonic{now + 1000000, local ? local->device : 0, local ? local->inode : 1};
    if (local) {
        check(MuxClock::supported(pair.fd[0], monotonic, now), "same-clock AF_UNIX endpoint refused");
        auto bad = monotonic;
        bad.time_inode ^= 1;
        check(!MuxClock::supported(pair.fd[0], bad, now), "different namespace accepted");
    } else {
        check(!MuxClock::supported(pair.fd[0], monotonic, now), "unknown time namespace appeared supported");
    }
    check(!MuxClock::supported(-1, monotonic, now), "uninspectable socket accepted");
    MuxClock::Anchors tokens{1,2,3,4,5,6,7,8};
    MuxDeadline grant{1000000, MuxDeadline::anchor_device, 1};
    const auto due = MuxClock::anchored_due(now, now + 100, tokens, grant);
    check(due && *due == now + 1000000, "anchor was rebased on receive time");
    check(!MuxClock::anchored_due(now, now, tokens, grant), "consumed token could grant time twice");
    grant.time_inode = 2;
    grant.bound_ns = 0;
    check(!MuxClock::anchored_due(now, now, tokens, grant), "zero grant accepted");
    grant.bound_ns = MuxClock::maximum_nanos + 1;
    check(!MuxClock::anchored_due(now, now, tokens, grant), "oversize grant accepted");
    grant.bound_ns = 1;
    check(!MuxClock::anchored_due(now, now + MuxClock::maximum_anchor_age_ns + 1, tokens, grant),
          "stale anchor could grant time later");
    check(!MuxClock::anchored_due(now + 1, now, tokens, grant), "future anchor accepted");
    grant.time_inode = 99;
    check(!MuxClock::anchored_due(now, now, tokens, grant), "wrong worker incarnation accepted");
}

void timed_process(const char* program) {
    Pair pair;
    Child child(program, pair.fd[1], "--timed-numeric");
    platform::close_socket(pair.take(1));
    Host endpoint(pair.take(0));
    constexpr MuxKey a{0, 1}, b{1, 1};
    const auto tokens = read_anchor(endpoint.socket.descriptor());
    const auto due = stamp() + 450000000;
    endpoint.send(a, 0, K::Assign, assign("times out"), expiry(tokens[0], due));
    endpoint.send(b, 0, K::Assign, assign("keeps running"), expiry(tokens[1], stamp() + 3000000000));
    endpoint.send(a, 1, K::BodyEnd);
    endpoint.send(b, 1, K::BodyEnd);
    existing_calls(endpoint, a);
    existing_calls(endpoint, b);
    while (stamp() <= due) std::this_thread::sleep_for(1ms);
    endpoint.send(b, 2, K::Return, call(2, 19, true));
    endpoint.send(b, 3, K::Return, call(1, 17, true));
    verify_response(endpoint, b, 200, 17 | (19 << 8));
    // A still owns physical credits. Returning its already-issued work
    // cannot wake successful application continuations after the deadline.
    endpoint.send(a, 2, K::Return, call(1, 99, true));
    endpoint.send(a, 3, K::Return, call(2, 98, true));
    verify_response(endpoint, a, 504);
    child.finish();
}

void replayed_anchor_process(const char* program) {
    Pair pair;
    Child child(program, pair.fd[1], "--replayed-anchor");
    platform::close_socket(pair.take(1));
    Host endpoint(pair.take(0));
    const auto grant = expiry(read_anchor(endpoint.socket.descriptor())[0], stamp() + 3000000000);
    constexpr MuxKey first{0, 1};
    endpoint.send(first, 0, K::Assign, assign("valid token"), grant);
    endpoint.send(first, 1, K::BodyEnd);
    existing_calls(endpoint, first);
    const auto replay = encode_mux({{1, 1}, host, 0, K::Assign, assign("replayed token"), grant});
    check(::send(endpoint.socket.descriptor(), replay.data(), replay.size(), MSG_DONTWAIT | MSG_NOSIGNAL) ==
          static_cast<ssize_t>(replay.size()), "could not issue stale test grant");
    child.finish();
}

void timed_app_process(const char* program, const char* image, bool native = false) {
    Pair pair;
    Child child(program, pair.fd[1], native ? "--native-timed-app" : "--timed-app", image);
    platform::close_socket(pair.take(1));
    Host endpoint(pair.take(0));
    constexpr MuxKey late{0, 1}, live{1, 1};
    auto request = get("already late", "/?expired");
    // SDK wall-clock metadata is not used for elapsed-time enforcement.
    request.deadline = 1;
    const auto tokens = read_anchor(endpoint.socket.descriptor());
    const auto host_due = stamp() + 100000000;
    const auto delayed = expiry(tokens[0], host_due);
    // The frame is committed in the host send queue with a valid remaining
    // budget, but bytes do not reach the worker until after the deadline.
    check(endpoint.socket.queue({late, host, 0, K::Assign, encode_assign(request), delayed}) == R::Accepted,
          "could not stage a timely grant behind a delayed transport");
    while (stamp() <= host_due) std::this_thread::sleep_for(1ms);
    endpoint.flush();
    endpoint.send(late, 1, K::BodyEnd);
    request.request_id = "within budget";
    request.target = "/?fresh";
    endpoint.send(live, 0, K::Assign, encode_assign(request), expiry(tokens[1], stamp() + 3000000000));
    endpoint.send(live, 1, K::BodyEnd);
    verify_response(endpoint, late, 504);
    const auto head = decode_head(endpoint.take(live, K::Head).body);
    const auto body = endpoint.take(live, K::BodyChunk).body;
    check(head && head->status == 200 && std::string(body.begin(), body.end()) == "/fresh",
          "expired request was admitted into the SDK App or peer wall-clock metadata controlled its deadline");
    endpoint.take(live, K::BodyEnd);
    endpoint.take(live, K::Done);
    check(endpoint.socket.retire(live), "timed SDK App peer did not retire");
    child.finish();
}

void await_native_gate(int descriptor, std::size_t count) {
    while (count--) {
        pollfd waiting{descriptor, POLLIN, 0};
        check(::poll(&waiting, 1, 2000) == 1 && (waiting.revents & POLLIN),
              "native lifecycle fixture never parked its App");
        char marker = 0;
        check(::recv(descriptor, &marker, 1, MSG_DONTWAIT) == 1 && marker == 'R',
              "invalid native gate fixture acknowledgement");
    }
}

int native_lifecycle_worker(const char* image, bool peer_loss) {
    auto gate = std::make_shared<NativeAppResponseGate>(2, peer_loss ? 1 : 2, [] {
        check(::send(native_gate_ack_fd, "R", 1, MSG_DONTWAIT | MSG_NOSIGNAL) == 1,
              "could not acknowledge staged native App receipt");
    });
    const auto fds = gate->fixture_descriptors();
    WorkerMuxLoop loop(worker_fd, app_limits, 1024, 5, file_image(image), peer_loss ? 2 : 3,
                       WorkerMuxLoop::Profile::BodylessApp, WorkerMuxLoop::Deadlines::Conservative, gate);
    const auto outcome = loop.run(Clock::now() + 8s);
    check(gate->closed() && gate->outstanding() == 0, "worker left a native receipt or registration alive");
    for (const auto fd : fds)
        check(fd >= 0 && ::fcntl(fd, F_GETFD) < 0 && errno == EBADF, "worker retained a native kernel descriptor");
    if (peer_loss) {
        check(outcome.reason == WorkerMuxLoop::Stop::Disconnected && outcome.admitted == 1 &&
              outcome.abandoned == 1 && !outcome.cleaned && !outcome.expired &&
              gate->forwarded() == 0 && gate->stale_received() == 0,
              "peer close committed an App response or stranded a native receipt");
    } else {
        check(outcome.reason == WorkerMuxLoop::Stop::Drained && outcome.admitted == 3 &&
              outcome.expired == 2 && outcome.cleaned == 3 && !outcome.abandoned &&
              gate->forwarded() == 1 && gate->stale_received() == 2,
              "timed drain delivered a stale native receipt or failed to close");
    }
    return 0;
}

void paired_native_lifecycle(const char* program, const char* image) {
    Pair loss_socket, drain_socket, loss_ack, drain_ack;
    Child lost(program, loss_socket.fd[1], "--native-peer-loss", image, loss_ack.fd[1]);
    Child surviving(program, drain_socket.fd[1], "--native-deadline-drain", image, drain_ack.fd[1]);
    platform::close_socket(loss_socket.take(1));
    platform::close_socket(drain_socket.take(1));
    platform::close_socket(loss_ack.take(1));
    platform::close_socket(drain_ack.take(1));
    Host peer_loss(loss_socket.take(0));
    Host drain(drain_socket.take(0));
    const auto loss_tokens = read_anchor(peer_loss.socket.descriptor());
    const auto drain_tokens = read_anchor(drain.socket.descriptor());
    const MuxKey first{0, 1}, second{1, 1}, fresh{0, 2};
    peer_loss.send(first, 0, K::Assign, encode_assign(get("close while native", "/?never-respond")),
                   expiry(loss_tokens[0], stamp() + 3'000'000'000));
    peer_loss.send(first, 1, K::BodyEnd);
    const auto common_due = stamp() + 750'000'000;
    for (auto [key, token] : {std::pair{first, drain_tokens[0]}, std::pair{second, drain_tokens[1]}}) {
        drain.send(key, 0, K::Assign, encode_assign(get("two native expirations", "/?never-respond")),
                   expiry(token, common_due));
        drain.send(key, 1, K::BodyEnd);
    }
    await_native_gate(loss_ack.fd[0], 1);
    await_native_gate(drain_ack.fd[0], 2);
    check(::shutdown(peer_loss.socket.descriptor(), SHUT_RDWR) == 0, "could not close exact native worker peer");
    lost.finish(); // Child verifies receipt ownership and both kernel fds are already gone.
    verify_response(drain, first, 504);
    verify_response(drain, second, 504);
    drain.send(fresh, 0, K::Assign, encode_assign(get("fresh generation on surviving peer", "/?survivor")),
               expiry(drain_tokens[2], stamp() + 3'000'000'000));
    drain.send(fresh, 1, K::BodyEnd);
    await_native_gate(drain_ack.fd[0], 1);
    const auto head = decode_head(drain.take(fresh, K::Head).body);
    const auto payload = drain.take(fresh, K::BodyChunk);
    check(head && head->status == 200 && std::string(payload.body.begin(), payload.body.end()) == "/survivor",
          "unrelated worker lost its live response or received a stale generation");
    drain.take(fresh, K::BodyEnd);
    drain.take(fresh, K::Done);
    check(drain.socket.retire(fresh), "fresh terminal not released exactly once");
    surviving.finish();
}

void mailbox_races() {
    using Result = HttpWriterMailbox::Result;
    nvm::ResourceAmounts amounts{};
    amounts[static_cast<std::size_t>(nvm::RetainedResource::QueuedWork)] = 1;
    amounts[static_cast<std::size_t>(nvm::RetainedResource::ManagedBytes)] = 1024;
    nvm::ResourceBudget budget(amounts);
    auto mailbox = std::make_shared<HttpWriterMailbox>(1, 512, 512, budget);
    const auto due = Clock::now() + 2s;
    auto a = mailbox->prepare(get("old", "/"), due).key;
    check(a && mailbox->publish(*a) && mailbox->take().has_value(), "mailbox could not publish");
    check(mailbox->cancel(*a) && mailbox->take_cancellation(*a) && !mailbox->take_cancellation(*a),
          "disconnect was not an exactly-once reactor edge");
    const auto dropped = mailbox->wait(*a);
    check(dropped && dropped->result == Result::Disconnected && !mailbox->wait(*a) &&
          mailbox->detach(*a) && mailbox->active() == 1, "lost or repeated cancelled result");
    check(!mailbox->prepare(get("overload", "/"), due).key, "detached writer freed physical capacity");
    check(mailbox->complete(*a, std::nullopt), "physical cleanup not acknowledged");
    auto b = mailbox->prepare(get("new", "/"), due).key;
    check(b && a->generation != b->generation && !mailbox->complete(*a, std::nullopt) &&
          mailbox->publish(*b) && mailbox->take().has_value(), "stale completion reached reused slot");
    server::http::BufferedResponse response;
    response.body = "prepared";
    check(mailbox->complete(*b, std::move(response)), "live response not queued");
    const auto ready = mailbox->wait(*b);
    check(ready && ready->response.body == "prepared" && mailbox->cancel(*b),
          "writer cancellation between take and commit was lost");
    check(mailbox->commit_writer(*b, ready->result) == Result::Disconnected &&
          !mailbox->commit_writer(*b, ready->result), "cancelled responder could publish twice");
    check(!mailbox->prepare(get("reply stays charged", "/"), due).key &&
          mailbox->detach(*b) && !mailbox->active() && budget.snapshot().retained == nvm::ResourceAmounts{},
          "writer retention was unaccounted or credits leaked");
    auto c = mailbox->prepare(get("queued", "/"), due).key;
    check(c && mailbox->publish(*c), "could not queue drain fixture");
    mailbox->begin_drain();
    auto rejected = mailbox->wait(*c);
    check(rejected && rejected->result == Result::Unavailable && !mailbox->take() &&
          mailbox->detach(*c) && !mailbox->active(), "drain admitted queued work");
}

template <class Predicate>
void wait_ready(Predicate predicate, const char* message) {
    const auto until = Clock::now() + 3s;
    while (!predicate()) {
        if (Clock::now() >= until) throw std::runtime_error(message);
        std::this_thread::sleep_for(1ms);
    }
}

void live_http_mailbox(const char* program, const char* image) {
    Pair pair;
    Child child(program, pair.fd[1], "--http-mailbox-worker", image);
    platform::close_socket(pair.take(1));
    const auto anchors = read_anchor(pair.fd[0]);
    nvm::ResourceAmounts cap{};
    cap[static_cast<std::size_t>(nvm::RetainedResource::QueuedWork)] = 2;
    cap[static_cast<std::size_t>(nvm::RetainedResource::ManagedBytes)] = 4096;
    nvm::ResourceBudget budget(cap);
    auto mailbox = std::make_shared<HttpWriterMailbox>(2, 1024, 1024, budget);
    HttpFixture::Relay relay(pair.take(0), mailbox, anchors, app_limits);
    std::exception_ptr error;
    std::jthread reactor([&] {
        try {
            relay.run(Clock::now() + 7s);
        } catch (...) {
            error = std::current_exception();
            child.abort();
            relay.fail_physical();
        }
    });
    sockaddr_in address{};
    auto listener = HttpFixture::listen(address);
    std::vector<std::jthread> responders;
    auto disconnected = HttpFixture::connect(address, listener.value, "/hold-disconnected?lost", mailbox, responders);
    auto timed = HttpFixture::connect(address, listener.value, "/hold-timeout?late", mailbox, responders);
    wait_ready([&] { return relay.assigned == 2; }, "two HTTP requests did not reach the worker");
    {
        auto overloaded = HttpFixture::connect(address, listener.value, "/?overloaded", mailbox, responders);
        check(HttpFixture::reply(overloaded.value).first == 503, "mailbox overload started a third execution");
    }
    const linger reset{1, 0};
    check(::setsockopt(disconnected.value, SOL_SOCKET, SO_LINGER, &reset, sizeof(reset)) == 0, "could not force real TCP reset");
    platform::close_socket(disconnected.take());
    wait_ready([&] { return relay.cancelled_held == 1 && relay.retired == 1; },
               "disconnect did not reach the isolated worker and retire its physical state");
    // The worker's part of the slot is retired. The responder's part ends with
    // its thread, and the next request needs the slot.
    responders.front().join();
    {
        auto peer = HttpFixture::connect(address, listener.value, "/?healthy", mailbox, responders);
        check(HttpFixture::reply(peer.value) == std::pair<int, std::string>{200, "/healthy"},
              "unaffected HTTP peer received wrong or cross-request output");
    }
    check(HttpFixture::reply(timed.value).first == 504, "queued request did not respect the original HTTP deadline");
    platform::close_socket(timed.take());
    reactor.join();
    if (error) std::rethrow_exception(error);
    child.finish();
    // A client has its reply before the responder that wrote it gives up its
    // slot (serve_bodyless_mailbox), so the responders end before the check.
    responders.clear();
    check(relay.assigned == 3 && relay.cancelled_held == 2 && relay.retired == 3 && !mailbox->active() &&
          budget.snapshot().retained == nvm::ResourceAmounts{}, "mailbox leaked worker state or capacity");
}

void owner_writer_checks() {
    namespace http = neura::server::http;
    struct Writer final : http::ResponseWriter {
        const std::thread::id owner = std::this_thread::get_id();
        std::mutex connection;
        unsigned stages = 0;
        bool reset = false;
        http::StreamStatus start(int status, const std::vector<http::Header>&, std::optional<std::uint64_t> size) override {
            check(std::this_thread::get_id() == owner && !stages && status == 200 && size == 2,
                  "a non-owner or duplicate response committed");
            ++stages;
            return http::StreamStatus::Ready;
        }
        http::StreamStatus write(std::string_view reply) override {
            check(std::this_thread::get_id() == owner && stages == 1 && reply == "ok", "writer payload/ownership mismatch");
            ++stages;
            return http::StreamStatus::Ready;
        }
        http::StreamStatus finish() override {
            check(std::this_thread::get_id() == owner && stages == 2, "writer finished on the wrong thread or twice");
            ++stages;
            return http::StreamStatus::Ready;
        }
        bool started() const override { return stages != 0; }
        void on_cancel(std::function<void()> cancel) override {
            std::lock_guard lock(connection);
            if (reset && cancel) cancel();
        }
    };
    auto mailbox = std::make_shared<HttpWriterMailbox>(1, 1024, 1024,
                     nvm::ResourceBudget(nvm::ResourceBudget::unlimited()));
    http::RequestHead head;
    head.method = "GET";
    head.target = "/";
    Writer reset;
    reset.reset = true;
    server::serve_bodyless_mailbox(mailbox, get("reset-before-publish", "/"), head, reset, Clock::now() + 2s);
    check(!reset.stages && !mailbox->take() && !mailbox->active(), "already-reset writer published or emitted a response");
    std::jthread reactor([&] {
        std::optional<HttpWriterMailbox::Assignment> submitted;
        wait_ready([&] { submitted = mailbox->take(); return submitted.has_value(); }, "writer did not hand off request");
        http::BufferedResponse result;
        result.body = "ok";
        check(mailbox->complete(submitted->key, std::move(result)), "could not complete owning writer");
    });
    Writer success;
    server::serve_bodyless_mailbox(mailbox, get("owner", "/"), head, success, Clock::now() + 2s);
    reactor.join();
    check(success.stages == 3 && !mailbox->active(), "responder did not own exact payload and terminal response");
}

void live_worker_loss(const char* program, const char* image, bool native = false) {
    Pair pair;
    std::optional<Pair> ack;
    if (native) ack.emplace();
    Child child(program, pair.fd[1], native ? "--native-peer-loss" : "--http-mailbox-worker",
                image, ack ? ack->fd[1] : -1);
    const auto doomed = child.pid; // reactor is the sole reaper after launch
    platform::close_socket(pair.take(1));
    if (ack) platform::close_socket(ack->take(1));
    const auto anchors = read_anchor(pair.fd[0]);
    auto mailbox = std::make_shared<HttpWriterMailbox>(1, 1024, 1024,
                     nvm::ResourceBudget(nvm::ResourceBudget::unlimited()));
    HttpFixture::Relay relay(pair.take(0), mailbox, anchors, app_limits);
    std::atomic<bool> reaped{false};
    std::jthread reactor([&] {
        try {
            relay.run(Clock::now() + 5s);
        } catch (...) {
            child.abort();
            reaped = true;
            relay.fail_physical();
        }
    });
    sockaddr_in address{};
    auto listener = HttpFixture::listen(address);
    std::vector<std::jthread> responders;
    auto client = HttpFixture::connect(address, listener.value, native ? "/native-worker-loss" : "/hold-worker-loss",
                                       mailbox, responders);
    wait_ready([&] { return relay.assigned == 1; }, "worker-loss fixture never committed its assignment");
    if (ack) await_native_gate(ack->fd[0], 1); // App is genuinely parked on native readiness.
    check(::kill(doomed, SIGKILL) == 0, "could not stop the exact fixture worker");
    check(HttpFixture::reply(client.value).first == 502 && reaped && !relay.retired,
          "worker loss did not fail exactly once after reaping");
    platform::close_socket(client.take());
    reactor.join();
    wait_ready([&] { return mailbox->active() == 0; }, "failed worker retained its admission lease");
}

ImageDigest image_pin(const char* image) {
    std::ifstream stream(image, std::ios::binary);
    check(bool(stream), "could not hash prepared test image");
    const std::vector<std::uint8_t> bytes{std::istreambuf_iterator<char>(stream), {}};
    util::Sha256 sha;
    sha.update(bytes);
    return sha.finish();
}

void confined_isolate_dispatch(const char* image) {
    if (!PreparedMuxProcess::spawn_supported()) return;
    const auto approved = PreparedMuxImage::pin(image, image_pin(image));
    auto child = PreparedMuxProcess::start_isolated_dispatch_fixture(approved, 6, Clock::now() + 3s);
    const auto pid = child.pid();
    const auto anchors = child.receive_anchors(Clock::now() + 2s);
    Host endpoint(child.release_socket());
    std::size_t next_anchor = 0;
    const auto admit = [&](MuxKey key, std::string target) {
        endpoint.send(key, 0, K::Assign, encode_assign(get("isolated parked App", std::move(target))),
                      expiry(anchors.at(next_anchor++), stamp() + 4'000'000'000));
        endpoint.send(key, 1, K::BodyEnd);
    };
    const auto parked = [](Host& peer, MuxKey key) {
        const auto call = peer.take(key, K::Call).body;
        check(call.size() == 16 && mux::read_le(std::span(call).first(4)) == 1 &&
              mux::read_le(std::span(call).subspan(4, 4)) == WorkerMuxLoop::fixture_next_operation,
              "confined worker did not park on its approved typed App Next");
        return mux::read_le(std::span(call).subspan(8, 8));
    };
    const auto permit = [](std::uint64_t sequence) {
        std::vector<std::uint8_t> payload;
        mux::append_le(payload, 1, 4);
        mux::append_le(payload, 0, 4);
        mux::append_le(payload, 1, 4); // Fixed permission, not App data.
        mux::append_le(payload, sequence, 8);
        return payload;
    };
    const auto answer = [&](MuxKey key, std::string_view expected) {
        const auto head = decode_head(endpoint.take(key, K::Head).body);
        const auto chunk = endpoint.take(key, K::BodyChunk).body;
        check(head && head->status == 200 && head->body_length == static_cast<std::int64_t>(expected.size()) &&
              std::string(chunk.begin(), chunk.end()) == expected,
              "resumed confined App read another request's input or mutable globals");
        endpoint.take(key, K::BodyEnd);
        endpoint.take(key, K::Done);
        check(endpoint.socket.retire(key), "confined App did not release its exact route");
    };

    constexpr MuxKey a{0, 1}, b{1, 1}, c{0, 2}, d{1, 2}, e{0, 3}, f{1, 3};
    admit(a, "/?left");
    admit(b, "/?right");
    const auto left = parked(endpoint, a), right = parked(endpoint, b);
    check(left == right, "fixture did not exercise repeated host sequences in isolated VMs");
    {
        std::ifstream status("/proc/" + std::to_string(pid) + "/status");
        std::string line;
        unsigned long threads = 0, seccomp = 0, no_new_privs = 0;
        while (std::getline(status, line)) {
            if (line.starts_with("Threads:")) threads = std::stoul(line.substr(8));
            if (line.starts_with("Seccomp:")) seccomp = std::stoul(line.substr(8));
            if (line.starts_with("NoNewPrivs:")) no_new_privs = std::stoul(line.substr(11));
        }
        check(threads == 1 && seccomp == 2 && no_new_privs == 1,
              "two parked App isolates did not share one confined worker thread");
    }
    endpoint.send(b, 2, K::Return, permit(right));
    answer(b, "/right");
    check(!endpoint.buffered(a), "grant to peer resumed the wrong parked VM");
    endpoint.send(a, 2, K::Return, permit(left));
    answer(a, "/left");

    admit(c, "/?never-completed");
    const auto revoked = parked(endpoint, c);
    endpoint.send(c, 2, K::Cancel);
    admit(d, "/?healthy");
    endpoint.send(d, 2, K::Return, permit(parked(endpoint, d)));
    answer(d, "/healthy");
    check(!endpoint.buffered(c), "revocation retired credit before the late completion");
    endpoint.send(c, 3, K::Return, permit(revoked));
    verify_response(endpoint, c, 499);

    admit(e, "/?new-generation");
    const auto current = parked(endpoint, e);
    check(current == revoked, "fixture did not reuse the image-local sequence on a fresh generation");
    endpoint.send_retired_completion(c, 3, permit(revoked));
    admit(f, "/?independent");
    endpoint.send(f, 2, K::Return, permit(parked(endpoint, f)));
    answer(f, "/independent");
    check(!endpoint.buffered(e), "obsolete generation resumed the newly parked request");
    endpoint.send(e, 2, K::Return, permit(current));
    answer(e, "/new-generation");
    check(child.reap_until(Clock::now() + 2s) && ::waitpid(pid, nullptr, WNOHANG) == -1 && errno == ECHILD,
          "authenticated worker did not drain and reap all six isolates");

    auto rejected = PreparedMuxProcess::start_isolated_dispatch_fixture(approved, 1, Clock::now() + 3s);
    const auto grants = rejected.receive_anchors(Clock::now() + 2s);
    Host invalid(rejected.release_socket());
    invalid.send(a, 0, K::Assign, encode_assign(get("mismatched permit", "/?no-result")),
                 expiry(grants[0], stamp() + 4'000'000'000));
    invalid.send(a, 1, K::BodyEnd);
    invalid.send_expected_rejection(a, 2, K::Return, permit(parked(invalid, a) + 1));
    check(!rejected.reap_until(Clock::now() + 2s) && rejected.pid() < 0,
          "confined dispatcher accepted an incorrect VM host identity");
    check(invalid.socket.read_once() == MuxIo::Closed,
          "mismatched permission published traffic before the worker exited");
}

#include "bounded_ingress_fixture.hpp"
#include "credited_ingress_fixture.hpp"

void direct_child_discards_descriptors(const char* host_binary, const char* image, const ImageDigest& pin) {
    Pair worker, stray;
    const auto bytes = [&] {
        std::ifstream stream(image, std::ios::binary);
        return std::vector<std::uint8_t>(std::istreambuf_iterator<char>(stream), {});
    }();
    HttpFixture::Fd snapshot(::memfd_create("direct-sealed-test", MFD_CLOEXEC | MFD_ALLOW_SEALING));
    check(::write(snapshot.value, bytes.data(), bytes.size()) == static_cast<ssize_t>(bytes.size()) &&
          ::fcntl(snapshot.value, F_ADD_SEALS, F_SEAL_WRITE | F_SEAL_SHRINK | F_SEAL_GROW | F_SEAL_SEAL) == 0,
          "direct fixture could not seal image");
    HttpFixture::Fd zero(::open("/dev/null", O_RDWR | O_CLOEXEC));
    HttpFixture::Fd null_source(::fcntl(zero.value, F_DUPFD_CLOEXEC, 16));
    HttpFixture::Fd socket_source(::fcntl(worker.fd[1], F_DUPFD_CLOEXEC, 16));
    HttpFixture::Fd image_source(::fcntl(snapshot.value, F_DUPFD_CLOEXEC, 16));
    HttpFixture::Fd stray_source(::fcntl(stray.fd[1], F_DUPFD_CLOEXEC, 16));
    struct Actions {
        posix_spawn_file_actions_t value;
        Actions() { check(::posix_spawn_file_actions_init(&value) == 0, "direct spawn actions"); }
        ~Actions() { (void)::posix_spawn_file_actions_destroy(&value); }
    } actions;
    for (int fd = 0; fd < 3; ++fd)
        check(::posix_spawn_file_actions_adddup2(&actions.value, null_source.value, fd) == 0, "direct stdio");
    check(::posix_spawn_file_actions_adddup2(&actions.value, socket_source.value, PreparedMuxProcess::socket_fd) == 0 &&
          ::posix_spawn_file_actions_adddup2(&actions.value, image_source.value, PreparedMuxProcess::image_fd) == 0 &&
          ::posix_spawn_file_actions_adddup2(&actions.value, stray_source.value, 73) == 0, "direct mapped descriptors");
    auto digest = std::string(project::Sha256Digest::from_bytes(pin).hex());
    auto parent = std::to_string(::getpid());
    char command[] = "--nwm2-prepared-worker";
    char one[] = "1";
    char* args[] = {const_cast<char*>(host_binary), command, digest.data(), one, parent.data(), nullptr};
    char* env[] = {nullptr};
    struct Reap {
        pid_t pid = -1;
        ~Reap() {
            if (pid > 0) {
                (void)::kill(pid, SIGKILL);
                while (::waitpid(pid, nullptr, 0) < 0 && errno == EINTR) {}
            }
        }
    } child;
    check(::posix_spawn(&child.pid, host_binary, &actions.value, nullptr, args, env) == 0,
          "could not launch direct test child");
    platform::close_socket(stray.take(1));
    platform::close_socket(stray_source.take());
    platform::close_socket(worker.take(1));
    constexpr auto ready_size = ImageDigest{}.size() + 4;
    std::array<std::uint8_t, ready_size> ready{};
    std::size_t consumed = 0;
    const auto until = Clock::now() + 4s;
    while (consumed < ready.size() && Clock::now() < until) {
        const auto n = ::recv(worker.fd[0], ready.data() + consumed, ready.size() - consumed, MSG_DONTWAIT);
        if (n > 0) consumed += static_cast<std::size_t>(n);
        else if (n == 0 || (errno != EINTR && errno != EAGAIN && errno != EWOULDBLOCK)) break;
        else {
            pollfd wait{worker.fd[0], POLLIN, 0};
            (void)::poll(&wait, 1, 10);
        }
    }
    const std::array<std::uint8_t, 4> prefix{'N', 'M', '2', 'R'};
    check(consumed == ready.size() && std::equal(prefix.begin(), prefix.end(), ready.begin()) &&
          std::equal(pin.begin(), pin.end(), ready.begin() + prefix.size()), "direct worker did not finish actual activation");
    char junk;
    check(::recv(stray.fd[0], &junk, 1, MSG_DONTWAIT) == 0,
          "direct-entry activation failed to close an unexpected descriptor");
}

void prepared_worker_checks(const char* launcher, const char* host_binary, const char* image) {
    if (!PreparedMuxProcess::spawn_supported()) {
        std::cout << "prepared worker activation unavailable on this libc; no launcher fallback\n";
        return;
    }
    const auto pin = image_pin(image);
    auto wrong = pin;
    wrong.front() ^= 1;
    try {
        (void)PreparedMuxProcess::start(host_binary, image, wrong, 1, Clock::now() + 2s);
        throw std::logic_error("wrong digest launched a worker");
    } catch (const std::invalid_argument&) {}

    // Own exact-PID reaping instead of relying on global SIGCHLD or
    // automatic discard of exit status.
    {
        struct Restore {
            struct sigaction old{};
            ~Restore() { (void)::sigaction(SIGCHLD, &old, nullptr); }
        } restore;
        struct sigaction automatic{};
        automatic.sa_handler = SIG_IGN;
        ::sigemptyset(&automatic.sa_mask);
        check(::sigaction(SIGCHLD, &automatic, &restore.old) == 0, "could not prepare auto-reaping fixture");
        try {
            (void)PreparedMuxProcess::start(host_binary, image, pin, 1, Clock::now() + 2s);
            throw std::logic_error("an auto-reaped worker was launched");
        } catch (const std::invalid_argument&) {}
    }
    direct_child_discards_descriptors(host_binary, image, pin);

    // The helper intentionally forwards the inherited socket to a
    // grandchild, so SO_PEERCRED alone would match the socket creator.
    // Kernel SCM_CREDENTIALS must rule out that different ready signer.
    try {
        (void)PreparedMuxProcess::start(launcher, image, pin, 1, Clock::now() + 2s);
        throw std::logic_error("ready from a helper's child authenticated");
    } catch (const std::runtime_error& error) {
        check(std::string_view(error.what()).find("authenticate") != std::string_view::npos,
              "unexpected helper startup failure");
    }

    // Drain must interrupt a hung authenticated launch as well as
    // existing requests, never adopting the cancelled child.
    {
        const auto frozen = PreparedMuxImage::pin(image, pin);
        std::stop_source stop;
        const auto prior = Clock::now();
        std::jthread cancel([&] { std::this_thread::sleep_for(40ms); stop.request_stop(); });
        try {
            (void)PreparedMuxProcess::start(launcher, frozen, 3, prior + 3s, stop.get_token());
            throw std::logic_error("cancelled worker startup authenticated");
        } catch (const std::runtime_error&) {
            check(stop.stop_requested() && Clock::now() < prior + 1s,
                  "pending worker startup did not promptly respond to drain cancellation");
        }
    }
    const auto unsupported = std::filesystem::path(std::string(image) + ".unsupported.nvr");
    {
        const auto bytes = nvr::encode(scoped_image());
        std::ofstream output(unsupported, std::ios::binary | std::ios::trunc);
        output.write(reinterpret_cast<const char*>(bytes.data()), bytes.size());
        check(bool(output), "could not write unsupported profile fixture");
    }
    const auto unsupported_until = Clock::now() + 5s;
    try {
        (void)PreparedMuxProcess::start(host_binary, unsupported, image_pin(unsupported.c_str()), 1, unsupported_until);
        throw std::logic_error("unsupported approved image passed startup activation");
    } catch (const std::runtime_error& error) {
        check(std::string_view(error.what()).find("authenticate") != std::string_view::npos &&
              Clock::now() < unsupported_until, "unsupported image did not promptly close the worker peer");
    }

    // A syntactically verified serial image with no imports can return
    // success without ever answering the mandatory App startup request.
    auto silent_image = request_image();
    silent_image.imports.clear();
    silent_image.constants = {{1, {0, 0, 0, 0}}};
    nvr::Exit returned;
    returned.kind = nvr::ExitKind::Return;
    returned.arguments = {{nvr::ValueKind::Constant, 1, 0}};
    nvr::Block block;
    block.exits = {returned};
    silent_image.functions.front().blocks = {std::move(block)};
    const auto silent = std::filesystem::path(std::string(image) + ".silent.nvr");
    {
        const auto bytes = nvr::encode(silent_image);
        (void)nvr::load(bytes);
        std::ofstream output(silent, std::ios::binary | std::ios::trunc);
        output.write(reinterpret_cast<const char*>(bytes.data()), bytes.size());
        check(bool(output), "could not write missing-startup fixture");
    }
    const auto silent_until = Clock::now() + 5s;
    try {
        (void)PreparedMuxProcess::start(host_binary, silent, image_pin(silent.c_str()), 1, silent_until);
        throw std::logic_error("worker sent Ready without a response to its startup check");
    } catch (const std::runtime_error& error) {
        check(std::string_view(error.what()).find("authenticate") != std::string_view::npos &&
              Clock::now() < silent_until, "missing startup response hid the child exit until the deadline");
    }

    // Pin a normal App source image, then replace the source bytes after
    // readiness. The worker runs only the independent sealed snapshot.
    const auto snapshot_path = std::filesystem::path(std::string(image) + ".source-copy.nvr");
    std::filesystem::copy_file(image, snapshot_path, std::filesystem::copy_options::overwrite_existing);
    Pair extra;
    const int inherited = ::fcntl(extra.fd[1], F_GETFD);
    check(inherited >= 0 && ::fcntl(extra.fd[1], F_SETFD, inherited & ~FD_CLOEXEC) == 0,
          "could not create accidental inheritable descriptor fixture");
    auto process = PreparedMuxProcess::start(host_binary, snapshot_path, pin, 1, Clock::now() + 5s);
    platform::close_socket(extra.take(1));
    unsigned char stray = 0;
    check(::recv(extra.fd[0], &stray, sizeof(stray), MSG_DONTWAIT) == 0,
          "an unrelated inheritable descriptor escaped into the prepared worker");
    {
        std::ofstream changed(snapshot_path, std::ios::binary | std::ios::trunc);
        changed << "not an image";
    }
    HttpFixture::Fd channel(process.release_socket());
    const auto tokens = read_anchor(channel.value);
    auto mailbox = std::make_shared<HttpWriterMailbox>(1, 1024, 1024,
                      nvm::ResourceBudget(nvm::ResourceBudget::unlimited()));
    HttpFixture::Relay relay(channel.take(), mailbox, tokens, app_limits);
    std::exception_ptr error;
    std::jthread reactor([&] {
        try {
            relay.run(Clock::now() + 5s);
        } catch (...) {
            error = std::current_exception();
            process.terminate();
            relay.fail_physical();
        }
    });
    sockaddr_in address{};
    auto listener = HttpFixture::listen(address);
    std::vector<std::jthread> responders;
    auto client = HttpFixture::connect(address, listener.value, "/?pinned", mailbox, responders);
    check(HttpFixture::reply(client.value) == std::pair<int, std::string>{200, "/pinned"},
          "prepared worker reread the source pathname or changed live HTTP output");
    platform::close_socket(client.take());
    reactor.join();
    if (error) std::rethrow_exception(error);
    check(relay.assigned == 1 && relay.retired == 1 && process.reap_until(Clock::now() + 4s),
          "approved prepared worker did not drain and reap");
}

std::uint64_t samples(const server::PreparedAppCounters::Histogram& histogram) {
    return std::accumulate(histogram.begin(), histogram.end(), std::uint64_t{});
}

void mailbox_telemetry_conservation() {
    using Counter = server::PreparedAppCounters;
    using Result = HttpWriterMailbox::Result;
    nvm::ResourceAmounts limits{};
    limits[static_cast<std::size_t>(nvm::RetainedResource::QueuedWork)] = 2;
    limits[static_cast<std::size_t>(nvm::RetainedResource::ManagedBytes)] = 4096;
    HttpWriterMailbox mailbox(2, 1024, 1024, nvm::ResourceBudget(limits), true);
    nvm::ServerRequest request;
    request.method = "GET";
    request.target = "/fixture";
    const auto deadline = Clock::now() + 2s;
    const auto active = mailbox.prepare(request, deadline).key;
    const auto queued = mailbox.prepare(request, deadline).key;
    check(active && queued && mailbox.publish(*active) && mailbox.publish(*queued),
          "telemetry fixture did not publish two accepted reservations");
    auto t = mailbox.telemetry();
    check(t.enabled && t.accepted == 2 && t.queued == 2 && !t.active && !t.released,
          "queued telemetry does not conserve accepted credits");
    check(!mailbox.prepare(request, deadline).key, "synthetic overload exceeded two retained credits");
    check(mailbox.take().value().key == *active, "fixture did not take the first credit");
    check(mailbox.cancel(*active) && mailbox.detach(*active), "fixture did not detach the cancelled writer");
    t = mailbox.telemetry();
    check(t.active == 1 && t.queued == 1 && !t.released,
          "cancelled active credit was counted as physically released");
    mailbox.begin_drain();
    t = mailbox.telemetry();
    check(t.draining && t.queued == 0 && t.awaiting_writer == 1 && t.active == 1,
          "drain telemetry lost an active or still-attached credit");
    check(mailbox.wait(*queued).value().result == Result::Unavailable &&
          mailbox.commit_writer(*queued, Result::Unavailable) == Result::Unavailable && mailbox.detach(*queued),
          "queued drain outcome was not observed and detached");
    check(mailbox.complete(*active, std::nullopt), "physical ACK did not release the cancelled credit");
    check(!mailbox.prepare(request, deadline).key, "drain admitted a new virtual task");
    check(mailbox.prepare(request, Clock::now() - 1ms).refusal == Result::Timeout,
          "elapsed deadline was not recorded as a timeout");
    request.target = std::string(2048, 'a');
    check(!mailbox.prepare(request, deadline).key, "oversized request was not refused");
    t = mailbox.telemetry();
    check(t.accepted == 2 && t.released == 2 && !t.prepared && !t.queued && !t.active && !t.awaiting_writer
          && samples(t.credit_lifetime_us) == 2 && samples(t.writer_decision_us) == 1 && !t.saturated,
          "terminal mailbox telemetry or histogram count mismatch");
    const auto refused = [&](Counter::Refusal why) { return t.refused[static_cast<std::size_t>(why)]; };
    check(refused(Counter::Refusal::Expired) == 1 && refused(Counter::Refusal::RequestSize) == 1 &&
          refused(Counter::Refusal::Budget) == 1 && refused(Counter::Refusal::Draining) == 1 &&
          refused(Counter::Refusal::NoSlot) == 0, "refusal causes did not conserve the four failed admissions");
    check(mailbox.active() == 0, "diagnostics retained a completed request");
    Counter bucket;
    bucket.latency(bucket.writer_decision_us, 1000us);
    bucket.latency(bucket.writer_decision_us, 1001us);
    bucket.latency(bucket.writer_decision_us, 1000001us);
    check(bucket.writer_decision_us.front() == 1 && bucket.writer_decision_us[1] == 1 &&
          bucket.writer_decision_us.back() == 1, "latency bucket boundary changed");
    bucket.accepted = UINT64_MAX;
    bucket.increase(bucket.accepted);
    check(bucket.saturated && bucket.accepted == UINT64_MAX, "telemetry counter wrapped");
}

void prepared_supervisor_checks(const char* host_binary, const char* image) {
    const auto previous = std::filesystem::path(std::string(image) + ".supervisor-pin.nvr");
    std::filesystem::copy_file(image, previous, std::filesystem::copy_options::overwrite_existing);
    const auto pin = image_pin(image);
    // Validation happens before the caller can bind a listener, and the
    // exposed mailbox is backed by configured finite credits.
    try {
        PreparedMuxSupervisor supervisor(host_binary, previous, pin, {.mailbox_slots = 65});
        throw std::logic_error("oversize supervisor configuration was accepted");
    } catch (const std::invalid_argument&) {}
    PreparedMuxSupervisor supervisor(host_binary, previous, pin, {.mailbox_slots = 2, .requests_per_process = 2});
    const auto initial = supervisor.status();
    check(initial.process > 0 && initial.generations == 1 && initial.accepting,
          "initial prepared process was not ready before listener setup");
    bool permits_refused = false;
    try { supervisor.release_fixture_permits(); }
    catch (const std::logic_error&) { permits_refused = true; }
    check(permits_refused && supervisor.telemetry().pending_fixture_permits == 0,
          "installed legacy supervisor accepted a private fixture permit");
    std::filesystem::remove(previous); // Replacement must use the sealed copy.

    sockaddr_in address{};
    auto listener = HttpFixture::listen(address);
    std::vector<std::jthread> responders;
    const auto box = supervisor.mailbox();

    nvm::ServerRequest hold;
    hold.method = "GET";
    hold.target = "/local";
    hold.scheme = "http";
    const auto hold_a = box->prepare(hold, Clock::now() + 2s).key;
    const auto hold_b = box->prepare(hold, Clock::now() + 2s).key;
    check(hold_a && hold_b, "could not fill configured mailbox credits");
    auto overloaded = HttpFixture::connect(address, listener.value, "/?overloaded", box, responders);
    check(HttpFixture::reply(overloaded.value).first == 503 && supervisor.status().assigned == 0,
          "HTTP overload must fail before process assignment");
    check(box->detach(*hold_a) && box->detach(*hold_b), "admission reservations did not retire");

    auto first = HttpFixture::connect(address, listener.value, "/?first", box, responders);
    auto second = HttpFixture::connect(address, listener.value, "/?second", box, responders);
    check(HttpFixture::reply(first.value) == std::pair<int, std::string>{200, "/first"} &&
          HttpFixture::reply(second.value) == std::pair<int, std::string>{200, "/second"},
          "two live HTTP responders did not receive isolated exact App responses");
    platform::close_socket(first.take());
    platform::close_socket(second.take());
    platform::close_socket(overloaded.take());
    for (auto& responder : responders) responder.join();
    responders.clear();
    auto third = HttpFixture::connect(address, listener.value, "/?rolled", box, responders);
    check(HttpFixture::reply(third.value) == std::pair<int, std::string>{200, "/rolled"},
          "replacement reopened original App pathname or failed lifecycle rollover");
    const auto finished_by = Clock::now() + 1s;
    while (supervisor.status().retired < 3 && Clock::now() < finished_by) std::this_thread::sleep_for(1ms);
    const auto rotated = supervisor.status();
    check(rotated.generations == 2 && rotated.reaped == 1 && rotated.process != initial.process &&
          rotated.assigned == 3 && rotated.retired == 3 && rotated.lost == 0,
          ("finite assignment rollover did not reap the correct incarnation: " +
          std::to_string(rotated.generations) + "/" + std::to_string(rotated.reaped) +
          "/" + std::to_string(rotated.assigned) + "/" + std::to_string(rotated.retired) +
          "/" + std::to_string(rotated.lost)).c_str());
    check(::waitpid(initial.process, nullptr, WNOHANG) == -1 && errno == ECHILD,
          "superseded child not actually reaped by the supervisor");

    // The second incarnation has one unused assignment and cannot rotate
    // on capacity before this test kills it while idle.
    check(::kill(rotated.process, SIGKILL) == 0, "could not exercise actual worker loss");
    const auto restart_by = Clock::now() + 1s;
    while (supervisor.status().reaped < 2 && Clock::now() < restart_by) std::this_thread::sleep_for(1ms);
    check(supervisor.status().reaped == 2, "unexpected child exit was not reaped before replacement");
    auto recovered = HttpFixture::connect(address, listener.value, "/?recovered", box, responders);
    check(HttpFixture::reply(recovered.value) == std::pair<int, std::string>{200, "/recovered"},
          "healthy request did not recover after actual prepared child loss");
    while (supervisor.status().retired < 4 && Clock::now() < restart_by + 1s) std::this_thread::sleep_for(1ms);
    const auto before_drain = supervisor.status();
    check(before_drain.generations == 3 && before_drain.assigned == 4 && before_drain.retired == 4,
          "worker supervision retried an earlier committed request");
    supervisor.begin_drain(Clock::now() + 250ms);
    auto denied = HttpFixture::connect(address, listener.value, "/?after-drain", box, responders);
    check(HttpFixture::reply(denied.value).first == 503, "drain admitted an HTTP request");
    supervisor.join();
    for (auto* client : {&overloaded, &first, &second, &third, &recovered, &denied})
        if (client->value >= 0) platform::close_socket(client->take());
    for (auto& responder : responders) responder.join();
    check(!supervisor.status().accepting && supervisor.status().reaped == 3 &&
          supervisor.status().process == -1 && box->active() == 0,
          "host drain did not reap every owned child and retire every responder");
    check(::waitpid(before_drain.process, nullptr, WNOHANG) == -1 && errno == ECHILD,
          "final prepared child was not reaped");
    const auto telemetry = supervisor.telemetry();
    const auto& request = telemetry.requests;
    check(telemetry.generations == telemetry.reaped && telemetry.reaped == 3 && !telemetry.accepting &&
          request.enabled && request.draining && request.accepted == 6 && request.released == 6 &&
          !request.prepared && !request.queued && !request.active && !request.awaiting_writer &&
          std::accumulate(request.refused.begin(), request.refused.end(), std::uint64_t{}) == 2 &&
          samples(request.writer_decision_us) == 4 && samples(request.credit_lifetime_us) == 6,
          "prepared worker wire, retirement and host aggregate counts did not conserve after drain");
}

void confined_supervisor_lifecycle(const char* image) {
    if (!PreparedMuxProcess::spawn_supported()) return;
    using Phase = PreparedMuxSupervisor::ProcessPhase;
    using Refusal = server::PreparedAppCounters::Refusal;
    auto supervisor = PreparedMuxSupervisor::isolated_dispatch_fixture(image, image_pin(image),
        {.mailbox_slots = 2, .requests_per_process = 6});
    const auto initial = supervisor->status();
    check(initial.process > 0 && initial.accepting && supervisor->telemetry().phase == Phase::Ready,
          "confined supervisor reported readiness before authenticated activation");
    sockaddr_in address{};
    auto listener = HttpFixture::listen(address);
    const auto box = supervisor->mailbox();
    std::vector<std::jthread> responders;
    const auto connect = [&](std::string_view target) {
        return HttpFixture::connect(address, listener.value, target, box, responders, 3s);
    };
    const auto answer = [](HttpFixture::Fd& client, int code, std::string_view body = {}) {
        const auto output = HttpFixture::reply(client.value);
        check(output.first == code && (body.empty() || output.second == body),
              "confined lifecycle returned the wrong HTTP result");
        platform::close_socket(client.take());
    };
    auto doom_a = connect("/?owned-a");
    auto doom_b = connect("/?owned-b");
    wait_ready([&] { return supervisor->telemetry().pending_fixture_permits == 2; },
               "both HTTP App VMs did not reach parked continuations");
    const auto full = supervisor->telemetry();
    check(full.requests.active == 2 && !full.requests.queued && full.requests.accepted == 2 &&
          full.generations == 1 && full.phase == Phase::Ready && supervisor->status().process == initial.process,
          "two parked requests were not owned by the same confined incarnation");
    auto overloaded = connect("/?overloaded");
    answer(overloaded, 503);
    check(supervisor->status().assigned == 2, "overloaded request consumed a worker assignment");

    const linger reset{1, 0};
    check(::setsockopt(doom_a.value, SOL_SOCKET, SO_LINGER, &reset, sizeof(reset)) == 0,
          "could not exercise a real TCP reset while the isolated App was parked");
    platform::close_socket(doom_a.take());
    wait_ready([&] {
        return supervisor->status().retired == 1 && box->active() == 1 &&
            supervisor->telemetry().pending_fixture_permits == 1;
    }, "disconnection did not recover exactly one physically owned slot while preserving the parked peer");
    auto reused = connect("/?reused");
    wait_ready([&] { return supervisor->telemetry().pending_fixture_permits == 2; },
               "overload recovery did not reuse the retired slot in the same process");
    check(supervisor->status().process == initial.process && supervisor->status().assigned == 3,
          "overload recovery restarted or reused a stale request");

    check(::kill(initial.process, SIGKILL) == 0, "could not fault-inject the owned confined fixture process");
    answer(reused, 502);
    siginfo_t reaping{};
    check(::waitid(P_PID, static_cast<id_t>(initial.process), &reaping, WEXITED | WNOHANG | WNOWAIT) < 0 &&
          errno == ECHILD, "HTTP failure was written before physical process reap");
    answer(doom_b, 502);
    for (auto& responder : responders) responder.join();
    responders.clear();
    wait_ready([&] { return supervisor->telemetry().phase == Phase::NoProcess; },
               "the reaped generation did not finish its mailbox retirement boundary");
    const auto failed = supervisor->telemetry();
    check(failed.phase == Phase::NoProcess && failed.accepting && failed.reaped == 1 &&
          failed.unexpected_exits == 1 && failed.lost_assignments == 2 && !failed.restarted &&
          !failed.requests.active && !failed.pending_fixture_permits,
          "confined loss did not retire both physical assignment debts");

    // A new request may queue while the supervisor reauthenticates; no
    // successful activation means no Ready and no old assignment replay.
    auto survivor = connect("/?replacement");
    wait_ready([&] { return supervisor->telemetry().pending_fixture_permits == 1; },
               "fresh authenticated replacement did not park its own request");
    const auto replacement = supervisor->status();
    const auto recovered = supervisor->telemetry();
    check(replacement.process > 0 && replacement.process != initial.process && recovered.phase == Phase::Ready &&
          recovered.generations == 2 && recovered.restarted == 1 && replacement.assigned == 4 &&
          replacement.retired == 1 && !recovered.startup_failures,
          "unexpected loss did not reauthenticate exactly one replacement without retrying old work");

    supervisor->begin_drain(Clock::now() + 2s);
    auto denied = connect("/?after-drain");
    answer(denied, 503);
    check(supervisor->telemetry().phase == Phase::Draining && supervisor->telemetry().requests.draining &&
          !supervisor->telemetry().accepting, "drain still published readiness or accepted HTTP traffic");
    supervisor->release_fixture_permits();
    answer(survivor, 200, "/replacement");
    supervisor->join();
    for (auto& responder : responders) responder.join();

    const auto done = supervisor->telemetry();
    const auto& counted = done.requests;
    check(done.phase == Phase::Stopped && !done.accepting && counted.draining && done.generations == 2 &&
          done.reaped == 2 && done.restarted == 1 && done.unexpected_exits == 1 && done.lost_assignments == 2 &&
          !done.pending_fixture_permits && supervisor->status().retired == 2 && !box->active() &&
          counted.accepted == 4 && counted.released == 4 && !counted.saturated &&
          counted.refused[static_cast<std::size_t>(Refusal::Budget)] == 1 &&
          counted.refused[static_cast<std::size_t>(Refusal::Draining)] == 1 &&
          samples(counted.writer_decision_us) >= 3 && samples(counted.writer_decision_us) <= 4 &&
          samples(counted.credit_lifetime_us) == 4,
          "stopped confined supervisor did not conserve numeric credits and lifecycle counters");
}

void confined_deadline_fifo_recovery(const char* image) {
    if (!PreparedMuxProcess::spawn_supported()) return;
    auto supervisor = PreparedMuxSupervisor::isolated_dispatch_fixture(image, image_pin(image),
        {.mailbox_slots = 5, .requests_per_process = 8});
    const auto pid = supervisor->status().process;
    const auto box = supervisor->mailbox();
    sockaddr_in address{};
    auto listener = HttpFixture::listen(address);
    std::atomic<bool> owner_held{false}, owner_resume{false};
    std::vector<std::jthread> responders;
    const auto connect = [&](std::string_view target, std::chrono::milliseconds duration = 3500ms) {
        return HttpFixture::connect(address, listener.value, target, box, responders, duration);
    };
    const auto expect = [](HttpFixture::Fd& client, int status, std::string_view body = {}) {
        const auto response = HttpFixture::reply(client.value);
        check(response.first == status && (body.empty() || response.second == body), "deadline FIFO HTTP result mismatch");
        platform::close_socket(client.take());
    };
    auto deadline = connect("/?short-physical", 1450ms);
    auto peer_a = connect("/?stable-a");
    auto peer_b = connect("/?stable-b");
    wait_ready([&] { return supervisor->telemetry().pending_fixture_permits == 3; },
               "deadline FIFO fixture lacked three parked independent request VMs");

    auto expired = HttpFixture::connect_using(address, listener.value, "/?short-queued",
        [&](const server::http::RequestHead& head, auto& writer, auto, const std::function<bool()>& disconnected) {
            auto request = get("held queued responder", head.target);
            const auto earlier_app_deadline = Clock::now() + 300ms;
            server::serve_bodyless_mailbox(box, std::move(request), head, writer, earlier_app_deadline, [&] {
                // The writer owner has published but explicitly cannot
                // observe its timer. The actual host reactor must still
                // remove its ingress assignment while the queue is saturated.
                owner_held.store(true, std::memory_order_release);
                const auto cutoff = Clock::now() + 1900ms;
                while (!owner_resume && Clock::now() < cutoff) std::this_thread::sleep_for(1ms);
                return disconnected();
            });
        }, responders, 3500ms);
    wait_ready([&] { return owner_held && supervisor->telemetry().requests.queued == 1; },
               "short queued request was not published while its own TCP owner was stalled");
    // Occupy a higher mailbox slot before recycling the short queued one.
    // The old slot scanner would select a new request from the recycled
    // lower slot before this earlier publication.
    auto older = connect("/?older-published");
    wait_ready([&] {
        const auto stats = supervisor->telemetry();
        return stats.requests.queued == 1 && stats.requests.awaiting_writer == 1;
    }, "host did not expire the blocked queued owner independently of the connection thread");
    check(supervisor->status().assigned == 3 && supervisor->telemetry().pending_fixture_permits == 3 &&
          box->active() == 5 && !owner_resume, "queued deadline returned capacity before its HTTP owner detached");
    auto full = connect("/?bounded-while-owner-held");
    expect(full, 503);
    owner_resume = true;
    expect(expired, 504);
    wait_ready([&] { return box->active() == 4; }, "timed-out queued HTTP owner did not return exactly its own lease");

    auto newer = connect("/?newer-recycled-slot");
    wait_ready([&] { return supervisor->telemetry().requests.queued == 2; }, "expected two distinct waiting publications");
    expect(deadline, 504);
    wait_ready([&] {
        const auto stats = supervisor->telemetry();
        return supervisor->status().retired == 1 && supervisor->status().assigned == 4 &&
               stats.pending_fixture_permits == 3 && stats.requests.queued == 1;
    }, "physical deadline did not restore one lane with two independent VMs still parked");

    const linger rst{1, 0};
    check(::setsockopt(newer.value, SOL_SOCKET, SO_LINGER, &rst, sizeof(rst)) == 0,
          "could not reset the later publication at its actual TCP socket");
    platform::close_socket(newer.take());
    wait_ready([&] { return supervisor->telemetry().requests.queued == 0 && box->active() == 3; },
               "newer publication reached a physical lane before its older live predecessor");
    const auto surviving = supervisor->telemetry();
    check(supervisor->status().process == pid && supervisor->status().assigned == 4 &&
          surviving.pending_fixture_permits == 3 && !surviving.unexpected_exits && !surviving.lost_assignments,
          "deadline/queued reset restarted a healthy independent VM or retained provider credit");
    auto replacement = connect("/?fair-replacement");
    wait_ready([&] { return supervisor->telemetry().requests.queued == 1; }, "released queued capacity not reusable");
    supervisor->release_fixture_permits();
    expect(older, 200, "/older-published");
    expect(peer_a, 200, "/stable-a");
    expect(peer_b, 200, "/stable-b");
    expect(replacement, 200, "/fair-replacement");
    for (auto& responder : responders) responder.join();
    wait_ready([&] { return box->active() == 0 && supervisor->status().retired == 5; },
               "healthy responses did not retire exact VM/writer leases");
    check(supervisor->status().process == pid && !supervisor->telemetry().pending_fixture_permits,
          "physical provider permits survived finite request retirement");
    supervisor->begin_drain(Clock::now() + 700ms);
    supervisor->join();
    const auto stats = supervisor->telemetry();
    siginfo_t reaped{};
    check(stats.generations == 1 && stats.reaped == 1 && !stats.unexpected_exits && !stats.lost_assignments &&
          stats.requests.accepted == 7 && stats.requests.released == 7 && box->active() == 0 &&
          ::waitid(P_PID, static_cast<id_t>(pid), &reaped, WEXITED | WNOHANG | WNOWAIT) < 0 && errno == ECHILD,
          "mixed queued/physical deadline and TCP reset did not conserve exact process/HTTP credits");
}

void prepared_supervisor_stalled_child(const char* host_binary, const char* image) {
    PreparedMuxSupervisor supervisor(host_binary, image, image_pin(image), {.mailbox_slots = 2});
    const auto worker = supervisor.status().process;
    check(::kill(worker, SIGSTOP) == 0, "could not pause the test App worker");
    sockaddr_in address{};
    auto listener = HttpFixture::listen(address);
    std::vector<std::jthread> responders;
    const auto box = supervisor.mailbox();
    auto timed = HttpFixture::connect(address, listener.value, "/?timeout", box, responders);
    check(HttpFixture::reply(timed.value).first == 504,
          "stalled real App worker exceeded the original HTTP deadline");
    check(box->active() == 1 && supervisor.status().reaped == 0,
          "writer timeout released physical capacity before process cleanup");
    platform::close_socket(timed.take());
    for (auto& responder : responders) responder.join();
    responders.clear();
    const auto cleaned_by = Clock::now() + 1s;
    // The supervisor counts the loss before it gives back the slot.
    while ((supervisor.status().lost == 0 || box->active()) && Clock::now() < cleaned_by) std::this_thread::sleep_for(1ms);
    check(supervisor.status().lost == 1 && supervisor.status().reaped == 1 && box->active() == 0,
          "stalled App worker was not killed and reaped after bounded cleanup grace");
    check(::waitpid(worker, nullptr, WNOHANG) == -1 && errno == ECHILD,
          "stalled App child still had unreaped process state");
    auto healthy = HttpFixture::connect(address, listener.value, "/?peer", box, responders);
    check(HttpFixture::reply(healthy.value) == std::pair<int, std::string>{200, "/peer"} &&
          supervisor.status().assigned == 2,
          "healthy App peer did not run once in its replacement worker");
    platform::close_socket(healthy.take());
    for (auto& responder : responders) responder.join();
    supervisor.begin_drain(Clock::now() + 250ms);
    supervisor.join();
}

int fake_ready_child(std::string_view digest) {
    if (digest.size() != 64) return 1;
    std::vector<std::uint8_t> bytes{'N', 'M', '2', 'R'};
    for (std::size_t i = 0; i < digest.size(); i += 2) {
        unsigned byte = 0;
        if (std::from_chars(digest.data() + i, digest.data() + i + 2, byte, 16).ec != std::errc{}) return 1;
        bytes.push_back(static_cast<std::uint8_t>(byte));
    }
    return ::send(PreparedMuxProcess::socket_fd, bytes.data(), bytes.size(), MSG_NOSIGNAL) ==
           static_cast<ssize_t>(bytes.size()) ? 0 : 1;
}

int fake_ready_parent(char** argv) {
    if (std::string_view(argv[3]) == "3") {
        std::this_thread::sleep_for(5s);
        return 1;
    }
    char option[] = "--helper-fake-ready";
    char* child_argv[] = {argv[0], option, argv[2], nullptr};
    char* env[] = {nullptr};
    pid_t child = -1;
    if (::posix_spawn(&child, argv[0], nullptr, nullptr, child_argv, env) != 0) return 1;
    int status = 0;
    while (::waitpid(child, &status, 0) < 0) if (errno != EINTR) return 1;
    return WIFEXITED(status) ? WEXITSTATUS(status) : 1;
}

} // namespace

int main(int argc, char** argv) {
    try {
        if (argc == 6 && std::string_view(argv[1]) == PreparedMuxProcess::command &&
            std::string_view(argv[5]) == PreparedMuxProcess::isolated_dispatch_fixture_role) {
            bool installed_refused = false;
            try { (void)run_prepared_mux_worker(argc, argv); }
            catch (const std::invalid_argument&) { installed_refused = true; }
            check(installed_refused, "installed entry accepted the private dispatcher role");
            return run_prepared_isolated_dispatch_fixture(argc, argv);
        }
        if (argc == 6 && std::string_view(argv[1]) == PreparedMuxProcess::command &&
            std::string_view(argv[5]) == PreparedMuxProcess::credited_ingress_role) {
            bool installed_refused = false, prior_refused = false;
            try { (void)run_prepared_mux_worker(argc, argv); }
            catch (const std::invalid_argument&) { installed_refused = true; }
            try { (void)run_prepared_bounded_ingress_fixture(argc, argv); }
            catch (const std::invalid_argument&) { prior_refused = true; }
            check(installed_refused && prior_refused, "older roles accepted the credited ingress entry");
            return run_prepared_credited_ingress(argc, argv);
        }
        if (argc == 3 && std::string_view(argv[1]) == "--verify-credited-ingress") {
            credited_ingress(argv[2]);
            return 0;
        }
        if (argc == 6 && std::string_view(argv[1]) == PreparedMuxProcess::command &&
            std::string_view(argv[5]) == PreparedMuxProcess::bounded_ingress_fixture_role) {
            bool installed_refused = false, prior_fixture_refused = false;
            try { (void)run_prepared_mux_worker(argc, argv); }
            catch (const std::invalid_argument&) { installed_refused = true; }
            try { (void)run_prepared_isolated_dispatch_fixture(argc, argv); }
            catch (const std::invalid_argument&) { prior_fixture_refused = true; }
            check(installed_refused && prior_fixture_refused, "older worker entries accepted the private live ingress role");
            return run_prepared_bounded_ingress_fixture(argc, argv);
        }
        if (argc == 4 && std::string_view(argv[1]) == "--verify-bounded-ingress") {
            bounded_app_ingress(argv[2], argv[3]);
            return 0;
        }
        if (argc == 5 && std::string_view(argv[1]) == PreparedMuxProcess::command) return fake_ready_parent(argv);
        if (argc == 3 && std::string_view(argv[1]) == "--helper-fake-ready") return fake_ready_child(argv[2]);
        if (argc == 4 && std::string_view(argv[1]) == "--verify-prepared-worker") {
            prepared_worker_checks(argv[0], argv[2], argv[3]);
            if (PreparedMuxProcess::spawn_supported()) {
                prepared_supervisor_checks(argv[2], argv[3]);
                prepared_supervisor_stalled_child(argv[2], argv[3]);
            }
            return 0;
        }
        if (argc == 3 && std::string_view(argv[1]) == "--http-mailbox-worker") return app_worker(argv[2], true, true);
        if (argc == 3 && std::string_view(argv[1]) == "--verify-http-mailbox") {
            mailbox_races();
            mailbox_telemetry_conservation();
            owner_writer_checks();
            live_http_mailbox(argv[0], argv[2]);
            live_worker_loss(argv[0], argv[2]);
            return 0;
        }
        if (argc == 3 && std::string_view(argv[1]) == "--bodyless-app") return app_worker(argv[2], false);
        if (argc == 3 && std::string_view(argv[1]) == "--timed-app") return app_worker(argv[2], true);
        if (argc == 3 && std::string_view(argv[1]) == "--native-bodyless-app") return app_worker(argv[2], false, false, true);
        if (argc == 3 && std::string_view(argv[1]) == "--native-timed-app") return app_worker(argv[2], true, false, true);
        if (argc == 3 && std::string_view(argv[1]) == "--native-peer-loss") return native_lifecycle_worker(argv[2], true);
        if (argc == 3 && std::string_view(argv[1]) == "--native-deadline-drain") return native_lifecycle_worker(argv[2], false);
        if (argc == 3 && std::string_view(argv[1]) == "--verify-native-lifecycle") {
            paired_native_lifecycle(argv[0], argv[2]);
            live_worker_loss(argv[0], argv[2], /*native=*/true);
            return 0;
        }
        if (argc == 3 && std::string_view(argv[1]) == "--verify-app-native") {
            app_process(argv[0], argv[2], true);
            timed_app_process(argv[0], argv[2], true);
            return 0;
        }
        if (argc == 3 && std::string_view(argv[1]) == "--verify-isolated-fifo") {
            confined_deadline_fifo_recovery(argv[2]);
            return 0;
        }
        if (argc == 3 && std::string_view(argv[1]) == "--verify-app") {
            app_process(argv[0], argv[2]);
            timed_app_process(argv[0], argv[2]);
            confined_isolate_dispatch(argv[2]);
            confined_supervisor_lifecycle(argv[2]);
            confined_deadline_fifo_recovery(argv[2]);
            app_provider_ownership(argv[2]);
            return 0;
        }
        if (argc == 2) {
            const std::string_view option(argv[1]);
            if (option == "--timed-numeric") return worker_main(false, true);
            if (option == "--replayed-anchor") return worker_main(true, true);
            if (option == "--expect-malformed" || option == "--drain-worker")
                return worker_main(option == "--expect-malformed");
            return 1;
        }
        mailbox_races();
        mailbox_telemetry_conservation();
        owner_writer_checks();
        validate_timebase();
        drained_process(argv[0]);
        timed_process(argv[0]);
        replayed_anchor_process(argv[0]);
        rejected_process(argv[0], false);
        rejected_process(argv[0], true);
    } catch (const std::exception& error) {
        std::cerr << "FAIL: " << error.what() << "\n";
        return 1;
    }
    std::cout << "multiplexed worker process checks passed\n";
}
