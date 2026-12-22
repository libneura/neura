// The overlapping HTTP exchanges and TLS connects of several service states
// in one process, as concurrent in-process requests have them
// (docs/runtime/NVM.md, "HTTP client services"): each state has a limit of 16
// of its own, and nothing of one run is left to the next run of its state.
#include "nvm/providers.hpp"

#include <arpa/inet.h>
#include <netdb.h>
#include <poll.h>
#include <pthread.h>
#include <signal.h>
#include <sys/socket.h>
#include <sys/wait.h>
#include <unistd.h>

#ifdef NDEBUG
#undef NDEBUG
#endif
#include <cassert>
#include <algorithm>
#include <atomic>
#include <chrono>
#include <cstdlib>
#include <filesystem>
#include <iostream>
#include <iterator>
#include <map>
#include <memory>
#include <optional>
#include <string>
#include <string_view>
#include <thread>
#include <vector>
#ifdef NEURA_TEST_TLS
#include <openssl/evp.h>
#include <openssl/pem.h>
#include <openssl/ssl.h>
#include <openssl/x509v3.h>
#endif

using namespace neura::nvm;
using namespace std::chrono_literals;
using Clock = std::chrono::steady_clock;

// Linked with --wrap: a thread that is not the process's first waits here,
// before it closes its socket, until this many of them do.
namespace {
std::atomic<int> closes_wanted{0};
std::atomic<int> closing{0};
} // namespace
extern "C" int __real_close(int);
extern "C" int __wrap_close(int descriptor) {
    if (closes_wanted.load() && ::gettid() != ::getpid()) {
        ++closing;
        while (closing.load() < closes_wanted.load()) std::this_thread::sleep_for(1ms);
    }
    return __real_close(descriptor);
}

// Linked with --wrap: while `endless` is set, a wait of a thread that is not
// the process's first has no time limit, so only its event or a cancellation
// ends it. A lookup of a name under .stuck lasts as long.
namespace {
std::atomic<bool> endless{false};
std::atomic<int> waits{0};
std::atomic<int> lookups{0};
bool without_limit() { return endless.load() && ::gettid() != ::getpid(); }

// Holds the threads that reach it, except the process's first.
struct Gate {
    std::atomic<bool> closed{false};
    std::atomic<int> held{0};
    void pass() {
        if (!closed.load() || ::gettid() == ::getpid()) return;
        ++held;
        while (closed.load()) std::this_thread::sleep_for(1ms);
        --held;
    }
};
Gate before_poll, before_receive;
std::atomic<int> polls{0};
std::atomic<int> received{0};
std::atomic<int> shutdowns{0};
} // namespace
extern "C" ssize_t __real_recv(int, void*, size_t, int);
extern "C" ssize_t __wrap_recv(int descriptor, void* bytes, size_t size, int flags) {
    before_receive.pass();
    const auto count = __real_recv(descriptor, bytes, size, flags);
    if (count > 0) ++received;
    return count;
}
// What recv and poll are to a build with _FORTIFY_SOURCE that cannot tell the
// size at compile time (GCC with -fsanitize=undefined, for one).
extern "C" ssize_t __wrap___recv_chk(int descriptor, void* bytes, size_t size, size_t room, int flags) {
    assert(size <= room);
    return __wrap_recv(descriptor, bytes, size, flags);
}
extern "C" int __real_shutdown(int, int);
extern "C" int __wrap_shutdown(int descriptor, int directions) {
    ++shutdowns;
    return __real_shutdown(descriptor, directions);
}
extern "C" int __real_poll(pollfd*, nfds_t, int);
extern "C" int __wrap_poll(pollfd* items, nfds_t count, int timeout) {
    ++polls;
    before_poll.pass();
    if (!without_limit()) return __real_poll(items, count, timeout);
    ++waits;
    const int ready = __real_poll(items, count, -1);
    --waits;
    return ready;
}
extern "C" int __wrap___poll_chk(pollfd* items, nfds_t count, int timeout, size_t room) {
    assert(count <= room / sizeof(pollfd));
    return __wrap_poll(items, count, timeout);
}
extern "C" int __real_pthread_cond_clockwait(pthread_cond_t*, pthread_mutex_t*, clockid_t, const timespec*);
extern "C" int __wrap_pthread_cond_clockwait(pthread_cond_t* condition, pthread_mutex_t* mutex, clockid_t clock,
                                             const timespec* end) {
    if (!without_limit()) return __real_pthread_cond_clockwait(condition, mutex, clock, end);
    ++waits;
    const int result = ::pthread_cond_wait(condition, mutex);
    --waits;
    return result;
}
extern "C" int __real_getaddrinfo(const char*, const char*, const addrinfo*, addrinfo**);
extern "C" int __wrap_getaddrinfo(const char* name, const char* service, const addrinfo* hints, addrinfo** found) {
    if (!name || !std::string_view(name).ends_with(".stuck")) return __real_getaddrinfo(name, service, hints, found);
    ++lookups;
    while (endless.load()) std::this_thread::sleep_for(1ms);
    --lookups;
    return EAI_FAIL;
}

// A forked child has none of its parent's threads, so what they own (their start
// arguments, what only their stacks point to) is a leak to LeakSanitizer there.
// Such a child says so, and the leak check at its end is left out. Its exit
// handlers and static destructors run as ever, under AddressSanitizer too, and
// the check of the test's own process stays. Nothing else calls this function.
namespace {
bool forked_child = false;
} // namespace
extern "C" __attribute__((visibility("default"), used)) int __lsan_is_turned_off();
extern "C" int __lsan_is_turned_off() { return forked_child ? 1 : 0; }

#ifdef NEURA_TEST_TLS
// Linked with --wrap: every TLS exchange and connect makes a context, then
// reads the system's CA certificates.
namespace {
std::atomic<bool> hold_contexts{false};
std::atomic<int> held_contexts{0};
std::atomic<int> certificate_reads{0};
} // namespace
extern "C" SSL_CTX* __real_SSL_CTX_new(const SSL_METHOD*);
extern "C" SSL_CTX* __wrap_SSL_CTX_new(const SSL_METHOD* method) {
    ++held_contexts;
    while (hold_contexts.load()) std::this_thread::sleep_for(1ms);
    --held_contexts;
    return __real_SSL_CTX_new(method);
}
extern "C" int __real_SSL_CTX_set_default_verify_paths(SSL_CTX*);
extern "C" int __wrap_SSL_CTX_set_default_verify_paths(SSL_CTX* context) {
    ++certificate_reads;
    return __real_SSL_CTX_set_default_verify_paths(context);
}
#endif

namespace {
constexpr int limit = 16;
constexpr std::uint32_t busy = 17;
constexpr auto patience = 30s;

#ifdef NEURA_TEST_TLS
const std::string& certificate_file() {
    static const std::string path =
        (std::filesystem::temp_directory_path() / ("neura-fetch-runs-" + std::to_string(::getpid()) + ".pem")).string();
    return path;
}
#endif

template <class Condition> bool eventually(Condition condition) {
    const auto end = Clock::now() + patience;
    while (!condition()) {
        if (Clock::now() >= end) return false;
        std::this_thread::sleep_for(1ms);
    }
    return true;
}

// Accepts every connection. A request for /now... is answered with its own
// path at once, one for /part... with a body that ends with the connection,
// of which it holds back that end, and any other once release() has been
// called, which also closes the connections of /part...; bytes that are no
// HTTP request are never answered. `open` counts connections whose client
// has sent something and has not closed.
class Peer {
public:
    Peer() : listener_(::socket(AF_INET, SOCK_STREAM | SOCK_CLOEXEC, 0)) {
        sockaddr_in address{};
        address.sin_family = AF_INET;
        address.sin_addr.s_addr = htonl(INADDR_LOOPBACK);
        socklen_t size = sizeof address;
        assert(listener_ >= 0 && ::bind(listener_, reinterpret_cast<sockaddr*>(&address), size) == 0);
        assert(::listen(listener_, SOMAXCONN) == 0);
        assert(::getsockname(listener_, reinterpret_cast<sockaddr*>(&address), &size) == 0);
        port = ntohs(address.sin_port);
        worker_ = std::jthread([this](std::stop_token stop) { run(stop); });
    }
    ~Peer() {
        worker_.request_stop();
        worker_.join();
        ::close(listener_);
    }
    std::string url(const std::string& path) const { return "http://127.0.0.1:" + std::to_string(port) + path; }
    void release(bool value = true) { released_ = value; }
    bool wait_open(int count) const {
        return eventually([&] { return open.load() == count; });
    }

    int port = 0;
    std::atomic<int> open{0};

private:
    struct Client {
        std::string received{};
        bool answered = false;
        bool parted = false;
    };

    void run(std::stop_token stop) {
        std::map<int, Client> clients;
        const auto close = [&](int descriptor) {
            const auto found = clients.find(descriptor);
            if (!found->second.received.empty()) --open;
            clients.erase(found);
            ::close(descriptor);
        };
        while (!stop.stop_requested()) {
            std::vector<pollfd> items{{listener_, POLLIN, 0}};
            for (const auto& [descriptor, client] : clients) items.push_back({descriptor, POLLIN, 0});
            __real_poll(items.data(), items.size(), 2);
            if (items[0].revents) {
                const int descriptor = ::accept4(listener_, nullptr, nullptr, SOCK_CLOEXEC);
                if (descriptor >= 0) clients.emplace(descriptor, Client{});
            }
            for (std::size_t i = 1; i < items.size(); ++i) {
                if (!items[i].revents) continue;
                char block[4096];
                const auto count = __real_recv(items[i].fd, block, sizeof block, 0);
                if (count <= 0) {
                    close(items[i].fd);
                    continue;
                }
                auto& client = clients.at(items[i].fd);
                if (client.received.empty()) ++open;
                client.received.append(block, static_cast<std::size_t>(count));
            }
            for (auto& [descriptor, client] : clients) {
                const auto& head = client.received;
                if (client.answered || !head.starts_with("GET /") || head.find("\r\n\r\n") == std::string::npos) continue;
                const auto path = head.substr(4, head.find(' ', 4) - 4);
                if (path.starts_with("/part")) {
                    constexpr std::string_view part = "HTTP/1.1 200 OK\r\n\r\npart";
                    if (!client.parted) assert(::send(descriptor, part.data(), part.size(), MSG_NOSIGNAL) != 0);
                    client.parted = true;
                    if (released_) client.answered = __real_shutdown(descriptor, SHUT_WR) == 0;
                    continue;
                }
                if (!path.starts_with("/now") && !released_) continue;
                const auto answer = "HTTP/1.1 200 OK\r\nContent-Length: " + std::to_string(path.size()) + "\r\n\r\n" + path;
                assert(::send(descriptor, answer.data(), answer.size(), MSG_NOSIGNAL) != 0);
                client.answered = true;
            }
        }
        for (const auto& [descriptor, client] : clients) ::close(descriptor);
    }

    const int listener_;
    std::atomic<bool> released_{false};
    std::jthread worker_;
};

// One service state, as an execution owns one.
struct State {
    StringSink output, error;
    StringSource input{""};
    StandardServices services{output, error, input, grants()};
    HostRegistry registry;

    static Capabilities grants() {
        Capabilities granted;
        granted.net = granted.http_client = true;
        return granted;
    }
    State() { services.register_all(registry); }

    std::variant<HostCompletion, PendingOperation> begin(const char* name, std::uint32_t version,
                                                         std::vector<HostValue> arguments) {
        auto* service = registry.find(name, version);
        assert(service);
        const auto now = std::chrono::duration_cast<std::chrono::nanoseconds>(Clock::now().time_since_epoch()).count();
        return service->begin(HostRequest{0, 0, std::move(arguments), nullptr, now});
    }
    static std::vector<HostValue> get(const std::string& url) {
        return {{0, "GET", {}}, {0, url, {}}, {}, {}, {30'000'000'000, {}, {}}, {}};
    }
    // The pending exchange, or nothing when it is refused as Busy.
    std::optional<PendingOperation> fetch(const std::string& url) {
        return pending(begin("neura.http.fetch", 2, get(url)));
    }
    std::optional<PendingOperation> connect(int port) {
        return pending(begin("neura.net.tls.connect_overlapped", 1,
                             {{0, "127.0.0.1", {}}, {static_cast<std::uint64_t>(port), {}, {}},
                              {30'000'000'000, {}, {}}, {}, {}, {}, {12, {}, {}}, {13, {}, {}}, {}, {}, {}}));
    }
    static std::optional<PendingOperation> pending(std::variant<HostCompletion, PendingOperation> started) {
        if (auto* operation = std::get_if<PendingOperation>(&started)) return std::move(*operation);
        const auto& answer = std::get<HostCompletion>(started);
        assert(!answer.success && answer.value.bits == busy);
        return std::nullopt;
    }
};

using Operations = std::map<std::string, PendingOperation>;

// Starts `count` exchanges, each of which must be admitted.
Operations start(State& state, const Peer& peer, const std::string& prefix, int count) {
    Operations operations;
    for (int i = 0; i < count; ++i) {
        const auto path = prefix + std::to_string(i);
        auto operation = state.fetch(peer.url(path));
        assert(operation);
        operations.emplace(path, std::move(*operation));
    }
    return operations;
}

// Every operation answers with the path that it asked for.
void finish(Operations& operations) {
    for (auto& [path, operation] : operations) {
        std::optional<HostCompletion> answer;
        assert(eventually([&] { return (answer = operation.attempt(false)).has_value(); }));
        assert(answer->success && answer->value.elements.at(0).bits == 200 && answer->value.elements.at(2).bytes == path);
    }
    operations.clear();
}

void separate_budgets() {
    Peer peer;
    State first, second;
    auto one = start(first, peer, "/first", limit);
    auto two = start(second, peer, "/second", limit);
    assert(peer.wait_open(2 * limit));
    assert(!first.fetch(peer.url("/now")) && !second.fetch(peer.url("/now")));
    // The form that waits is refused too.
    const auto wait = [&peer](State& state) {
        return state.registry.find("neura.http.fetch", 2)
            ->invoke(HostRequest{0, 0, State::get(peer.url("/now")), nullptr, 0});
    };
    auto refused = wait(first);
    assert(!refused.success && refused.value.bits == busy);
    // A module session is part of its host's run and has no limit of its
    // own; its end leaves the exchanges of the host alone.
    {
        State module;
        module.services.share_exchanges(first.services);
        refused = wait(module);
        assert(!refused.success && refused.value.bits == busy);
        assert(!module.fetch(peer.url("/now")));
    }
    assert(peer.wait_open(2 * limit));
    // A finished exchange makes room for one more, and only in its state.
    second.services.end_run();
    assert(!first.fetch(peer.url("/now")));
    two.clear();
    peer.release();
    finish(one);
    auto next = start(first, peer, "/next", limit);
    finish(next);
}

void next_run_of_a_state() {
    Peer peer;
    State state;
    for (int round = 0; round < 3; ++round) {
        // The operations outlive their run here, as no driver keeps them.
        peer.release(false);
        auto left = start(state, peer, "/left" + std::to_string(round) + "-", limit);
        assert(peer.wait_open(limit));
        const auto started = Clock::now();
        state.services.end_run();
        assert(Clock::now() - started < patience / 2);
        // At once all 16 again, and their own answers.
        auto next = start(state, peer, "/next" + std::to_string(round) + "-", limit);
        assert(!state.fetch(peer.url("/now")));
        peer.release();
        finish(next);
        for (auto& [path, operation] : left) {
            const auto answer = operation.attempt(false);
            assert(answer && !answer->success && answer->value.bits == host_error::cancelled);
        }
        assert(peer.wait_open(0));
    }
    // A state that is destroyed ends its exchanges.
    peer.release(false);
    {
        State short_lived;
        auto left = start(short_lived, peer, "/left", limit);
        assert(peer.wait_open(limit));
    }
    assert(peer.wait_open(0));
}

void concurrent_states() {
    Peer peer;
    std::vector<std::jthread> threads;
    for (int thread = 0; thread < 8; ++thread) {
        threads.emplace_back([&peer, thread] {
            State state;
            for (int run = 0; run < 12; ++run) {
                const auto name = std::to_string(thread) + "-" + std::to_string(run) + "-";
                auto answered = start(state, peer, "/now" + name, limit / 2);
                auto left = start(state, peer, "/held" + name, limit / 2);
                if (run % 3 != 0) finish(answered);
                if (run % 3 == 2) left.clear();
                state.services.end_run();
            }
        });
    }
    threads.clear();
    assert(peer.wait_open(0));
}

void tls_connects() {
    Peer peer;
    State first, second;
    {
        const auto probe = first.begin("neura.net.tls.connect_overlapped", 1,
                                       {{0, "127.0.0.1", {}}, {0, {}, {}}, {1, {}, {}}, {}, {}, {}, {12, {}, {}},
                                        {13, {}, {}}, {}, {}, {}});
        const auto* answer = std::get_if<HostCompletion>(&probe);
        if (answer && answer->value.bits == host_error::unsupported) return;
    }
    first.services.end_run();
    const auto connect = [&peer](State& state) {
        std::vector<PendingOperation> operations;
        for (int i = 0; i < limit; ++i) {
            auto operation = state.connect(peer.port);
            assert(operation);
            operations.push_back(std::move(*operation));
        }
        assert(!state.connect(peer.port));
        return operations;
    };
    auto one = connect(first);
    auto two = connect(second);
    assert(peer.wait_open(2 * limit));
    // The handshakes never end, and no stream exists when the run ends.
    one.clear();
    first.services.end_run();
    assert(peer.wait_open(limit));
    one = connect(first);
    assert(peer.wait_open(2 * limit));
    first.services.end_run();
    second.services.end_run();
    assert(peer.wait_open(0));
    // The same for exchanges in their handshake, and before it.
    const auto secure = "https://127.0.0.1:" + std::to_string(peer.port) + "/";
    for (const bool wait : {true, false}) {
        std::vector<PendingOperation> left;
        for (int i = 0; i < limit; ++i) {
            auto operation = first.fetch(secure);
            assert(operation);
            left.push_back(std::move(*operation));
        }
        if (wait) assert(peer.wait_open(limit));
        first.services.end_run();
        assert(peer.wait_open(0));
    }
}

// The end of their run answers operations that nobody has cancelled.
void assert_cancelled(const Operations& operations) {
    for (const auto& [path, operation] : operations) {
        const auto answer = operation.attempt(false);
        assert(answer && !answer->success && answer->value.bits == host_error::cancelled);
    }
}

// A cancellation ends every kind of wait itself: here nothing else would.
void cancelled_waits() {
    State state;
    endless = true;
    const auto cancel_all = [&state](Operations operations) {
        assert(operations.size() == limit && eventually([] { return waits.load() == limit; }));
        operations.clear();
        assert(eventually([] { return waits.load() == 0; }));
        state.services.end_run();
    };
    // A TLS connect that its run has ended has no answer: nobody asks for one.
    const auto end_all = [&state](const Operations& operations, bool answered = true) {
        assert(operations.size() == limit && eventually([] { return waits.load() == limit; }));
        state.services.end_run();
        assert(waits.load() == 0);
        if (answered) assert_cancelled(operations);
    };

    // For an answer. A cancelled exchange leaves the others as they are.
    Peer peer;
    end_all(start(state, peer, "/left", limit));
    cancel_all(start(state, peer, "/left", limit));
    auto rest = start(state, peer, "/rest", limit);
    assert(peer.wait_open(limit) && eventually([] { return waits.load() == limit; }));
    assert(rest.begin()->second.attempt(true));
    rest.erase(rest.begin());
    assert(peer.wait_open(limit - 1) && eventually([] { return waits.load() == limit - 1; }));
    peer.release();
    finish(rest);
    state.services.end_run();

    // For a connection that its peer does not take.
    {
        const int listener = ::socket(AF_INET, SOCK_STREAM | SOCK_CLOEXEC, 0);
        sockaddr_in address{};
        address.sin_family = AF_INET;
        address.sin_addr.s_addr = htonl(INADDR_LOOPBACK);
        socklen_t size = sizeof address;
        assert(::bind(listener, reinterpret_cast<sockaddr*>(&address), size) == 0 && ::listen(listener, 0) == 0);
        assert(::getsockname(listener, reinterpret_cast<sockaddr*>(&address), &size) == 0);
        std::vector<int> queue;
        for (int i = 0; i < 4; ++i) {
            queue.push_back(::socket(AF_INET, SOCK_STREAM | SOCK_CLOEXEC | SOCK_NONBLOCK, 0));
            (void)::connect(queue.back(), reinterpret_cast<sockaddr*>(&address), size);
        }
        const auto opening = [&] {
            Operations operations;
            for (int i = 0; i < limit; ++i) {
                auto operation = state.fetch("http://127.0.0.1:" + std::to_string(ntohs(address.sin_port)) + "/");
                assert(operation);
                operations.emplace(std::to_string(i), std::move(*operation));
            }
            return operations;
        };
        end_all(opening());
        cancel_all(opening());
        for (const int descriptor : queue) ::close(descriptor);
        ::close(listener);
    }

    // For a name, of which four are looked up and the others wait for a turn.
    const auto named = [&] {
        Operations operations;
        for (int i = 0; i < limit; ++i) {
            auto operation = state.fetch("http://" + std::to_string(i) + ".stuck/");
            assert(operation);
            operations.emplace(std::to_string(i), std::move(*operation));
        }
        return operations;
    };
    end_all(named());
    assert(eventually([] { return lookups.load() == 4; }));
    cancel_all(named());
    endless = false;
    assert(eventually([] { return lookups.load() == 0; }));

#ifdef NEURA_TEST_TLS
    // For a handshake.
    Peer silent;
    endless = true;
    for (const bool exchange : {true, false}) {
        const auto shaking = [&] {
            Operations operations;
            for (int i = 0; i < limit; ++i) {
                auto operation = exchange ? state.fetch("https://127.0.0.1:" + std::to_string(silent.port) + "/")
                                          : state.connect(silent.port);
                assert(operation);
                operations.emplace(std::to_string(i), std::move(*operation));
            }
            assert(silent.wait_open(limit));
            return operations;
        };
        end_all(shaking(), exchange);
        cancel_all(shaking());
    }
    endless = false;
#endif
}

// A cancellation between an exchange's look at its flag and its poll ends the
// poll, and one before the wait keeps the exchange from polling at all.
void cancelled_at_the_wait() {
    Peer peer;
    State state;
    endless = true;
    before_receive.closed = true;
    auto operations = start(state, peer, "/left", limit);
    assert(eventually([] { return before_receive.held.load() == limit; }));
    before_poll.closed = true;
    before_receive.closed = false;
    assert(eventually([] { return before_poll.held.load() == limit; }));
    int ended = shutdowns.load();
    for (auto& [path, operation] : operations) assert(operation.attempt(true));
    assert(shutdowns.load() == ended + limit);
    before_poll.closed = false;
    state.services.end_run();

    before_receive.closed = true;
    operations = start(state, peer, "/left", limit);
    assert(eventually([] { return before_receive.held.load() == limit; }));
    const int polled = polls.load();
    ended = shutdowns.load();
    for (auto& [path, operation] : operations) assert(operation.attempt(true));
    assert(shutdowns.load() == ended);
    before_receive.closed = false;
    state.services.end_run();
    assert(polls.load() == polled);
    endless = false;
}

// The part of an answer that has arrived is no answer, although the shut
// connection looks like the end of a body that ends with its connection.
void cancelled_with_a_part() {
    Peer peer;
    State state;
    for (const bool complete : {true, false}) {
        const int before = received.load();
        auto operations = start(state, peer, "/part", limit);
        assert(eventually([&] { return received.load() == before + limit; }));
        if (complete) {
            peer.release();
            for (auto& [path, operation] : operations) {
                std::optional<HostCompletion> answer;
                assert(eventually([&] { return (answer = operation.attempt(false)).has_value(); }));
                assert(answer->success && answer->value.elements.at(2).bytes == "part");
            }
            peer.release(false);
        }
        state.services.end_run();
        if (!complete) assert_cancelled(operations);
    }
}

// A cancellation never shuts a socket that another thread has opened under the
// number of one that the exchange has closed.
void cancelled_beside_new_sockets() {
    Peer peer;
    std::atomic<bool> stop{false};
    std::vector<std::thread> threads;
    for (int i = 0; i < 3; ++i) threads.emplace_back([&stop] {
        while (!stop.load()) {
            int pair[2];
            assert(::socketpair(AF_UNIX, SOCK_STREAM | SOCK_CLOEXEC, 0, pair) == 0);
            for (int round = 0; round < 3; ++round) {
                char byte = 'x';
                assert(::send(pair[0], &byte, 1, MSG_NOSIGNAL) == 1 && __real_recv(pair[1], &byte, 1, 0) == 1);
                assert(::send(pair[1], &byte, 1, MSG_NOSIGNAL) == 1 && __real_recv(pair[0], &byte, 1, 0) == 1);
            }
            ::close(pair[0]);
            ::close(pair[1]);
        }
    });
    for (int i = 0; i < 4; ++i) threads.emplace_back([&stop, &peer, i] {
        State state;
        for (unsigned round = 0; !stop.load(); ++round) {
            // The cancellations meet exchanges that are about to end.
            auto dropped = start(state, peer, "/now-dropped", limit / 2);
            auto kept = start(state, peer, "/now-kept", limit / 2);
            std::this_thread::sleep_for(std::chrono::microseconds((round * 397 + static_cast<unsigned>(i) * 91) % 4000));
            for (auto& [path, operation] : dropped) (void)operation.attempt(true);
            finish(kept);
            state.services.end_run();
        }
    });
    std::this_thread::sleep_for(3s);
    stop = true;
    for (auto& thread : threads) thread.join();
}

#ifdef NEURA_TEST_TLS
// An exchange or connect that is cancelled before it reads the certificates
// never does, so the end of its run does not wait for the read.
void cancelled_before_certificates() {
    Peer peer;
    State state;
    const auto secure = "https://127.0.0.1:" + std::to_string(peer.port) + "/";
    for (const bool exchange : {true, false}) {
        hold_contexts = true;
        const auto reads = certificate_reads.load();
        std::vector<PendingOperation> operations;
        for (int i = 0; i < limit; ++i) {
            auto operation = exchange ? state.fetch(secure) : state.connect(peer.port);
            assert(operation);
            operations.push_back(std::move(*operation));
        }
        assert(eventually([] { return held_contexts.load() == limit; }));
        for (auto& operation : operations) assert(operation.attempt(true));
        operations.clear();
        hold_contexts = false;
        state.services.end_run();
        assert(certificate_reads.load() == reads);
    }
}

// The same over TLS, whose reads end in other ways.
class TlsPeer {
public:
    explicit TlsPeer(const std::string& certificate_file)
        : context_(SSL_CTX_new(TLS_server_method())), key_(EVP_EC_gen("P-256")), certificate_(X509_new()) {
        assert(context_ && key_ && certificate_ && X509_set_version(certificate_, X509_VERSION_3));
        assert(ASN1_INTEGER_set(X509_get_serialNumber(certificate_), 1));
        assert(X509_gmtime_adj(X509_getm_notBefore(certificate_), -3600));
        assert(X509_gmtime_adj(X509_getm_notAfter(certificate_), 24 * 3600));
        auto* name = X509_NAME_new();
        assert(X509_NAME_add_entry_by_txt(name, "CN", MBSTRING_ASC, reinterpret_cast<const unsigned char*>("peer"), -1,
                                          -1, 0));
        assert(X509_set_subject_name(certificate_, name) && X509_set_issuer_name(certificate_, name));
        X509_NAME_free(name);
        auto* address = X509V3_EXT_conf_nid(nullptr, nullptr, NID_subject_alt_name, "IP:127.0.0.1");
        assert(address && X509_add_ext(certificate_, address, -1));
        X509_EXTENSION_free(address);
        assert(X509_set_pubkey(certificate_, key_) && X509_sign(certificate_, key_, EVP_sha256()));
        assert(SSL_CTX_use_certificate(context_, certificate_) == 1 && SSL_CTX_use_PrivateKey(context_, key_) == 1);
        auto* file = std::fopen(certificate_file.c_str(), "w");
        assert(file && PEM_write_X509(file, certificate_) == 1 && std::fclose(file) == 0);

        sockaddr_in local{};
        local.sin_family = AF_INET;
        local.sin_addr.s_addr = htonl(INADDR_LOOPBACK);
        socklen_t size = sizeof local;
        listener_ = ::socket(AF_INET, SOCK_STREAM | SOCK_CLOEXEC, 0);
        assert(::bind(listener_, reinterpret_cast<sockaddr*>(&local), size) == 0 && ::listen(listener_, SOMAXCONN) == 0);
        assert(::getsockname(listener_, reinterpret_cast<sockaddr*>(&local), &size) == 0);
        port = ntohs(local.sin_port);
    }
    ~TlsPeer() {
        ::close(listener_);
        X509_free(certificate_);
        EVP_PKEY_free(key_);
        SSL_CTX_free(context_);
    }

    // Takes `count` connections and answers each with a part of a body. Ends
    // the body with a close_notify, or waits until the client has gone.
    std::vector<std::thread> serve(int count, bool complete) {
        std::vector<std::thread> threads;
        for (int i = 0; i < count; ++i) threads.emplace_back([this, complete] {
            // This side's writes to a connection that is gone. The exchanges
            // keep the signal's default action.
            sigset_t broken_pipe;
            sigemptyset(&broken_pipe);
            sigaddset(&broken_pipe, SIGPIPE);
            assert(::pthread_sigmask(SIG_BLOCK, &broken_pipe, nullptr) == 0);
            const int descriptor = ::accept4(listener_, nullptr, nullptr, SOCK_CLOEXEC);
            auto* ssl = SSL_new(context_);
            assert(descriptor >= 0 && ssl && SSL_set_fd(ssl, descriptor) == 1 && SSL_accept(ssl) == 1);
            char block[4096];
            assert(SSL_read(ssl, block, sizeof block) > 0);
            constexpr std::string_view part = "HTTP/1.1 200 OK\r\n\r\npart";
            assert(SSL_write(ssl, part.data(), static_cast<int>(part.size())) == static_cast<int>(part.size()));
            ++parted;
            if (complete) (void)SSL_shutdown(ssl);
            while (SSL_read(ssl, block, sizeof block) > 0) {}
            SSL_free(ssl);
            ::close(descriptor);
        });
        return threads;
    }

    int port = 0;
    std::atomic<int> parted{0};

private:
    SSL_CTX* const context_;
    EVP_PKEY* const key_;
    X509* const certificate_;
    int listener_ = -1;
};

void cancelled_with_a_part_over_tls() {
    TlsPeer peer(certificate_file());
    State state;
    for (const bool complete : {true, false}) {
        peer.parted = 0;
        auto threads = peer.serve(limit, complete);
        endless = !complete;
        Operations operations;
        for (int i = 0; i < limit; ++i) {
            auto operation = state.fetch("https://127.0.0.1:" + std::to_string(peer.port) + "/");
            assert(operation);
            operations.emplace(std::to_string(i), std::move(*operation));
        }
        if (complete) {
            for (auto& [path, operation] : operations) {
                std::optional<HostCompletion> answer;
                assert(eventually([&] { return (answer = operation.attempt(false)).has_value(); }));
                assert(answer->success && answer->value.elements.at(2).bytes == "part");
            }
        } else {
            assert(eventually([&] { return peer.parted.load() == limit && waits.load() == limit; }));
            std::this_thread::sleep_for(20ms); // for the parts to arrive
        }
        state.services.end_run();
        if (!complete) assert_cancelled(operations);
        endless = false;
        for (auto& thread : threads) thread.join();
    }
}
#endif

#ifndef __SANITIZE_THREAD__
// ThreadSanitizer does not support threads in the child of a process that
// has threads.
void fork_child() {
    Peer peer;
    State state;
    auto left = start(state, peer, "/left", limit);
    assert(peer.wait_open(limit));
    const auto child = ::fork();
    assert(child >= 0);
    if (child == 0) {
        forked_child = true;
        ::alarm(60);
        state.services.end_run();
        // The parent's peer holds these, so all 16 are in flight at the 17th.
        const auto held = start(state, peer, "/child", limit);
        assert(!state.fetch(peer.url("/now")));
        state.services.end_run();
        auto next = start(state, peer, "/now-child", limit);
        finish(next);
        std::exit(0);
    }
    int status = 0;
    assert(::waitpid(child, &status, 0) == child && WIFEXITED(status) && WEXITSTATUS(status) == 0);
    // The parent's exchanges are untouched.
    peer.release();
    finish(left);
}

// A process that ends by _exit does not wait for its last run's exchanges:
// they are cancelled, and their threads are left running.
void leave_at_exit() {
    Peer peer;
    int in_flight[2];
    assert(::pipe(in_flight) == 0);
    const auto child = ::fork();
    assert(child >= 0);
    if (child == 0) {
        ::alarm(60);
        const auto threads = [] {
            const std::filesystem::directory_iterator tasks("/proc/self/task");
            return std::distance(begin(tasks), end(tasks));
        };
        {
            State state;
            const auto left = start(state, peer, "/left", limit);
            char told = 0;
            assert(::read(in_flight[0], &told, 1) == 1);
            // No exchange can end before the gate opens.
            closes_wanted = limit + 1;
            state.services.leave_exchanges();
            state.services.end_run();
            assert(threads() == limit + 1);
            assert(eventually([] { return closing.load() == limit; }));
            closes_wanted = 0;
        }
        // They end by themselves, as far as the process lives on.
        assert(eventually([&] { return threads() == 1; }));
        ::_exit(0);
    }
    assert(peer.wait_open(limit) && ::write(in_flight[1], "", 1) == 1);
    int status = 0;
    assert(::waitpid(child, &status, 0) == child && WIFEXITED(status) && WEXITSTATUS(status) == 0);
    assert(peer.wait_open(0));
    ::close(in_flight[0]);
    ::close(in_flight[1]);
}

// The exit handler cancels the exchanges of all runs before it waits for any,
// so many live runs do not add up their waits of up to 50 ms. Here no exchange
// ends until all of them are cancelled: an exit that ended one run after the
// other would never get past the first.
void many_live_at_exit() {
    constexpr int states = 32;
    Peer peer;
    int in_flight[2];
    assert(::pipe(in_flight) == 0);
    const auto child = ::fork();
    assert(child >= 0);
    if (child == 0) {
        forked_child = true;
        ::alarm(60);
        for (int i = 0; i < states; ++i) {
            auto* left = new Operations(start(*new State, peer, "/left", limit));
            assert(left->size() == limit);
        }
        char told = 0;
        assert(::read(in_flight[0], &told, 1) == 1);
        closes_wanted = states * limit;
        std::exit(0);
    }
    assert(peer.wait_open(states * limit) && ::write(in_flight[1], "", 1) == 1);
    const auto told = Clock::now();
    int status = 0;
    assert(::waitpid(child, &status, 0) == child && WIFEXITED(status) && WEXITSTATUS(status) == 0);
    std::cout << "exit with " << states << " live runs: "
              << std::chrono::duration_cast<std::chrono::milliseconds>(Clock::now() - told).count() << " ms\n";
    ::close(in_flight[0]);
    ::close(in_flight[1]);
}
#endif

// The exit handler ends the exchanges of a state that is never destroyed. The
// static pointers keep it reachable at exit: it is left on purpose, no leak.
void live_at_exit() {
    static auto* const peer = new Peer;
    static auto* const state = new State;
    static auto* const left = new Operations(start(*state, *peer, "/left", limit));
    assert(left->size() == limit && peer->wait_open(limit));
}
} // namespace

int main() {
#ifdef NEURA_TEST_TLS
    // The CA file of every https exchange here: a certificate of TlsPeer.
    assert(::setenv("SSL_CERT_FILE", certificate_file().c_str(), 1) == 0);
#endif
#ifndef __SANITIZE_THREAD__
    fork_child();
    leave_at_exit();
    many_live_at_exit();
#endif
    separate_budgets();
    next_run_of_a_state();
    concurrent_states();
    tls_connects();
    cancelled_waits();
    cancelled_at_the_wait();
    cancelled_with_a_part();
    cancelled_beside_new_sockets();
#ifdef NEURA_TEST_TLS
    cancelled_with_a_part_over_tls();
    cancelled_before_certificates();
#endif
#ifdef NEURA_TEST_TLS
    std::filesystem::remove(certificate_file());
#endif
    live_at_exit();
    std::cout << "ok" << std::endl;
}
