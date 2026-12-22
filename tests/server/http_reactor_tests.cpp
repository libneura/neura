// The event-loop server of src/server/http_reactor.hpp over loopback TCP. Most
// cases use one executor, so that a request that held up its loop would hold
// up every other connection.
#include "platform/blocking_hook.hpp"
#include "server/http_reactor.hpp"

#include <arpa/inet.h>
#include <array>
#include <atomic>
#include <cerrno>
#include <csignal>
#include <ctime>
#include <future>
#include <iostream>
#include <latch>
#include <netinet/in.h>
#include <optional>
#include <poll.h>
#include <random>
#include <stdexcept>
#include <sys/socket.h>
#include <thread>
#include <utility>
#include <unistd.h>
#include <vector>

namespace {

using namespace neura::server::http;
using namespace std::chrono_literals;
using neura::platform::before_blocking;
using std::string;
using std::string_view;

void check(bool condition, string_view message) {
    if (!condition) throw std::runtime_error(string(message));
}

string get(string_view target, bool close = false) {
    return "GET " + string(target) + " HTTP/1.1\r\nHost: test\r\n" + (close ? "Connection: close\r\n" : "") + "\r\n";
}

string ok(string_view body, bool close = false) {
    return "HTTP/1.1 200 OK\r\nContent-Length: " + std::to_string(body.size()) + "\r\n" +
           (close ? "Connection: close\r\n" : "") + "\r\n" + string(body);
}

class Client {
public:
    explicit Client(std::uint16_t port, int receive_buffer = 0) : socket_(::socket(AF_INET, SOCK_STREAM | SOCK_CLOEXEC, 0)) {
        check(socket_ >= 0, "no client socket");
        const timeval timeout{10, 0};
        ::setsockopt(socket_, SOL_SOCKET, SO_RCVTIMEO, &timeout, sizeof timeout);
        ::setsockopt(socket_, SOL_SOCKET, SO_SNDTIMEO, &timeout, sizeof timeout);
        if (receive_buffer != 0) ::setsockopt(socket_, SOL_SOCKET, SO_RCVBUF, &receive_buffer, sizeof receive_buffer);
        sockaddr_in address{};
        address.sin_family = AF_INET;
        address.sin_port = htons(port);
        address.sin_addr.s_addr = htonl(INADDR_LOOPBACK);
        check(::connect(socket_, reinterpret_cast<const sockaddr*>(&address), sizeof address) == 0, "connect failed");
    }
    Client(Client&& other) noexcept : socket_(std::exchange(other.socket_, -1)) {}
    ~Client() { if (socket_ >= 0) ::close(socket_); }

    void send(string_view bytes) const {
        while (!bytes.empty()) {
            const auto count = ::send(socket_, bytes.data(), bytes.size(), MSG_NOSIGNAL);
            check(count > 0, "client send failed");
            bytes.remove_prefix(static_cast<std::size_t>(count));
        }
    }
    void expect(string_view wanted, string_view what) const {
        string got(wanted.size(), '\0');
        std::size_t have = 0;
        while (have < got.size()) {
            const auto count = ::recv(socket_, got.data() + have, got.size() - have, 0);
            if (count < 0 && errno == EINTR) continue;
            check(count > 0, string(what) + ": no response");
            have += static_cast<std::size_t>(count);
        }
        check(got == wanted, string(what) + ": wrong response " + got.substr(0, 200));
    }
    void ask(string_view target, string_view what) const {
        send(get(target));
        expect(ok(target), what);
    }
    string rest() const {
        string all;
        std::array<char, 4096> buffer;
        for (;;) {
            const auto count = ::recv(socket_, buffer.data(), buffer.size(), 0);
            if (count == 0) return all;
            if (count < 0 && errno == EINTR) continue;
            if (count < 0 && errno == ECONNRESET) return all;
            check(count > 0, "the connection was not closed");
            all.append(buffer.data(), static_cast<std::size_t>(count));
        }
    }
    void reset() {
        const linger now{1, 0};
        ::setsockopt(socket_, SOL_SOCKET, SO_LINGER, &now, sizeof now);
        ::close(std::exchange(socket_, -1));
    }
    void finish_writes() const { ::shutdown(socket_, SHUT_WR); }
    bool closed_within(std::chrono::milliseconds time) const {
        pollfd entry{socket_, POLLIN, 0};
        char byte = 0;
        return ::poll(&entry, 1, static_cast<int>(time.count())) == 1 && ::recv(socket_, &byte, 1, MSG_PEEK) <= 0;
    }

private:
    int socket_;
};

// A listener, its accept loop and a reactor, as the server host has them.
class Server {
public:
    explicit Server(Responder respond, std::size_t executors = 1, ListenerLimits limits = {})
        : listeners_(std::array{ListenEndpoint{"127.0.0.1", 0, std::nullopt}}, limits),
          reactor_(std::in_place, Reactor::Options{executors, 1ms},
                   [respond = std::move(respond)](const RequestHead& head, RequestBody& body, ResponseWriter& writer,
                                                  ConnectionClock::time_point deadline, const string& peer) {
                       check(peer == "127.0.0.1", "wrong peer address");
                       respond(head, body, writer, deadline);
                   }),
          accept_([this](std::stop_token stop) {
              while (!stop.stop_requested()) {
                  auto result = listeners_.accept_until(ConnectionClock::now() + 20ms);
                  if (result.status == AcceptStatus::Refused) ++refused;
                  if (result.status == AcceptStatus::Accepted) reactor_->adopt(std::move(*result.connection));
              }
          }) {}
    ~Server() { stop(); }

    void stop() {
        if (accept_.joinable()) {
            accept_.request_stop();
            accept_.join();
        }
        reactor_.reset();
    }
    std::uint16_t port() const { return listeners_.endpoints()[0].port; }
    Reactor::Stats stats() const { return reactor_->stats(); }
    template <typename Condition>
    void wait_until(Condition condition, string_view what) const {
        for (const auto end = ConnectionClock::now() + 10s; !condition(stats());) {
            check(ConnectionClock::now() < end, what);
            std::this_thread::sleep_for(1ms);
        }
    }

    std::atomic<int> refused{0};

private:
    ListenerSet listeners_;
    std::optional<Reactor> reactor_;
    std::jthread accept_;
};

void answer(ResponseWriter& writer, string_view body) {
    if (writer.start(200, {}, body.size()) != StreamStatus::Ready) return;
    if (writer.write(body) != StreamStatus::Ready) return;
    (void)writer.finish();
}

const Responder echo = [](const RequestHead& head, RequestBody&, ResponseWriter& writer, ConnectionClock::time_point) {
    answer(writer, head.target);
};

void keep_alive_and_pipelines() {
    std::atomic<std::size_t> finished{0};
    ListenerLimits limits;
    limits.http.response_finished = [&] { ++finished; };
    Server server(echo, 1, limits);
    const Client client(server.port());
    for (const char byte : get("/fragmented")) client.send({&byte, 1});
    client.expect(ok("/fragmented"), "a head sent byte by byte");
    client.send(get("/a") + get("/b") + get("/c") + get("/d").substr(0, 9));
    client.expect(ok("/a") + ok("/b") + ok("/c"), "a pipeline");
    client.send(get("/d").substr(9));
    client.expect(ok("/d"), "the rest of a pipelined head");
    client.send(get("/last", true) + get("/never"));
    check(client.rest() == ok("/last", true), "Connection: close did not end the exchange");
    check(finished == 6, "response_finished was not called once per request");
    check(server.stats().handed_over == 0, "an exchange that never waited gave its loop away");
}

// One connection's long pipeline takes turns with the other connections.
void pipeline_fairness() {
    std::atomic<int> served{0};
    std::atomic<int> at_other{-1};
    Server server([&](const RequestHead& head, RequestBody&, ResponseWriter& writer, ConnectionClock::time_point) {
        if (head.target == "/other") at_other = served.load();
        std::this_thread::sleep_for(200us);
        ++served;
        answer(writer, head.target);
    });
    const Client greedy(server.port());
    const Client other(server.port());
    other.ask("/warm", "a first request");
    constexpr int count = 400;
    string wire;
    string wanted;
    for (int i = 0; i < count; ++i) {
        wire += get("/" + std::to_string(i));
        wanted += ok("/" + std::to_string(i));
    }
    greedy.send(wire);
    while (served < 10) std::this_thread::sleep_for(100us);
    other.ask("/other", "a request during another connection's pipeline");
    check(at_other >= 0 && at_other < count / 2, "a pipeline of 400 went before another connection's request");
    greedy.expect(wanted, "the pipeline");
}

// A request that says it is about to wait frees its loop, and so does one that
// only computes. The connection stays in order and in use afterwards.
void blocking_and_long_requests() {
    std::atomic<bool> release{false};
    std::atomic<int> held{0};
    Server server([&](const RequestHead& head, RequestBody&, ResponseWriter& writer, ConnectionClock::time_point) {
        if (head.target == "/wait") {
            before_blocking();
            before_blocking();
            ++held;
            while (!release) std::this_thread::sleep_for(1ms);
        }
        if (head.target == "/spin") {
            ++held;
            while (!release) {}
        }
        answer(writer, head.target);
    });
    for (const char* target : {"/wait", "/spin"}) {
        release = false;
        held = 0;
        const Client slow(server.port());
        const Client other(server.port());
        slow.send(get(target) + get("/after"));
        while (held == 0) std::this_thread::yield();
        // The slow connection's pipelined bytes and its peer's half-close must
        // not make the loop spin while the request runs.
        const auto cpu = std::clock();
        const auto start = ConnectionClock::now();
        for (int i = 0; i < 20; ++i) other.ask("/quick", string("beside ") + target);
        check(ConnectionClock::now() - start < 2s, "requests waited for another connection's");
        if (string_view(target) == "/wait") {
            std::this_thread::sleep_for(300ms);
            check(std::clock() - cpu < CLOCKS_PER_SEC * 15 / 100, "an idle loop used the processor");
        }
        release = true;
        slow.expect(ok(target) + ok("/after"), "after a slow request");
        slow.ask("/again", "the connection after its loop changed hands");
    }
    check(server.stats().handed_over >= 1, "a wait did not give the loop away");
    // Counted once the loop has changed hands, so perhaps after all of these answers.
    server.wait_until([](const auto& stats) { return stats.taken_over >= 1; },
                      "the monitor did not take the loop from a long request");
}

// Many requests that all change hands at once, on more than one loop.
void many_blocking_requests() {
    Server server([&](const RequestHead& head, RequestBody&, ResponseWriter& writer, ConnectionClock::time_point) {
        if (head.target.ends_with('3')) before_blocking();
        if (head.target.ends_with('7')) {
            for (const auto end = ConnectionClock::now() + 3ms; ConnectionClock::now() < end;) {}
        }
        if (head.target.ends_with('5')) {
            before_blocking();
            std::this_thread::sleep_for(500us);
        }
        answer(writer, head.target);
    }, 2);
    std::vector<std::future<void>> clients;
    for (int c = 0; c < 16; ++c) {
        clients.push_back(std::async(std::launch::async, [&, c] {
            const Client client(server.port());
            for (int i = 0; i < 300; ++i) {
                const auto n = std::to_string(c * 1000 + i);
                if (i % 5 == 0) {
                    client.send(get("/p" + n) + get("/q" + n));
                    client.expect(ok("/p" + n) + ok("/q" + n), "a pair");
                } else {
                    client.ask("/" + n, "one of many");
                }
            }
        }));
    }
    for (auto& client : clients) client.get();
}

void request_bodies() {
    Server server(buffered([](const RequestHead& head, string_view body) {
        return BufferedResponse{200, head.target + ":" + string(body)};
    }));
    const Client slow(server.port());
    const Client other(server.port());
    slow.send("POST /slow HTTP/1.1\r\nHost: test\r\nContent-Length: 6\r\nExpect: 100-continue\r\n\r\n");
    slow.expect("HTTP/1.1 100 Continue\r\n\r\n", "100-continue");
    slow.send("abc");
    server.wait_until([](const auto& stats) { return stats.handed_over == 1; }, "a wait for a body kept its loop");
    other.send(get("/other"));
    other.expect(ok("/other:"), "beside a slow body");
    slow.send("def" + get("/next"));
    slow.expect(ok("/slow:abcdef") + ok("/next:"), "a slow body");
    // A body that is there with its head needs no wait.
    slow.send("POST /at-once HTTP/1.1\r\nHost: test\r\nContent-Length: 3\r\n\r\nxyz");
    slow.expect(ok("/at-once:xyz"), "a body sent with its head");
    check(server.stats().handed_over == 1, "a body sent with its head gave the loop away");
}

void write_backpressure() {
    const string large(24 * 1024 * 1024, 'x');
    ListenerLimits limits;
    limits.http.response_bytes = large.size();
    Server server([&](const RequestHead& head, RequestBody&, ResponseWriter& writer, ConnectionClock::time_point) {
        answer(writer, head.target == "/large" ? string_view(large) : string_view(head.target));
    }, 1, limits);
    const Client reader(server.port(), 4096);
    const Client other(server.port());
    other.ask("/first", "before a large response"); // A new connection is work, for which the monitor takes the loop.
    reader.send(get("/large"));
    server.wait_until([](const auto& stats) { return stats.handed_over == 1; }, "a full socket kept its loop");
    other.ask("/other", "beside a client that does not read");
    reader.expect(ok(large), "a large response");
    reader.ask("/small", "after a large response");
}

void failures_and_closes() {
    Server server([](const RequestHead& head, RequestBody&, ResponseWriter& writer, ConnectionClock::time_point) {
        if (head.target == "/throw") throw std::runtime_error("the handler failed on purpose");
        if (head.target == "/throw-other") throw 7;
        if (head.target == "/throw-detached") {
            before_blocking();
            throw std::runtime_error("the handler failed on purpose");
        }
        if (head.target != "/nothing") answer(writer, head.target);
    });
    const Client other(server.port());
    for (const char* target : {"/throw", "/throw-other", "/throw-detached"}) {
        const Client client(server.port());
        client.send(get(target));
        check(client.rest().empty(), "a handler's exception was answered");
        other.ask("/fine", "after a handler's exception");
    }
    const Client none(server.port());
    none.send(get("/nothing"));
    check(none.rest().starts_with("HTTP/1.1 500 "), "no response was not a 500");
    const Client bad(server.port());
    bad.send("nonsense\r\n\r\n" + get("/never"));
    check(bad.rest().starts_with("HTTP/1.1 400 "), "a malformed head was not a 400");
    const Client half(server.port());
    half.send(get("/half"));
    half.finish_writes();
    check(half.rest() == ok("/half"), "a half-closed client was not answered");
    // A client that keeps its side open holds the lingering connection for
    // 100 ms at most, and no thread and no other connection meanwhile.
    const Client lingering(server.port());
    lingering.send(get("/bye", true));
    lingering.expect(ok("/bye", true), "the last response");
    const auto start = ConnectionClock::now();
    other.ask("/fine", "beside a lingering close");
    check(ConnectionClock::now() - start < 80ms, "a lingering close held up its loop");
    server.wait_until([](const auto& stats) { return stats.connections == 1; }, "closed connections were not released");
}

void head_timeouts() {
    ListenerLimits limits;
    limits.http.head_timeout = 200ms;
    Server server(echo, 1, limits);
    const Client silent(server.port());
    const Client partial(server.port());
    const Client busy(server.port());
    partial.send("GET /par");
    const auto start = ConnectionClock::now();
    busy.ask("/one", "before the timeout");
    std::this_thread::sleep_for(120ms);
    partial.send("t");
    busy.ask("/two", "a response starts the next head's time");
    check(silent.rest().empty() && partial.rest().empty(), "a head timeout was answered");
    const auto took = ConnectionClock::now() - start;
    check(took >= 190ms && took < 2s, "a head timeout came at the wrong time");
    busy.ask("/three", "a connection within its time was closed");
    check(busy.rest().empty(), "an idle keep-alive connection was not closed");

    // Bytes that trickle in earn a head no more time, whatever connections
    // begin their wait meanwhile.
    const Client trickle(server.port());
    std::vector<Client> newer;
    const auto began = ConnectionClock::now();
    trickle.send("GET /");
    while (!trickle.closed_within(20ms)) {
        check(ConnectionClock::now() - began < 2s, "a head sent byte by byte had no deadline");
        newer.emplace_back(server.port());
        trickle.send("t");
    }
    check(ConnectionClock::now() - began >= 190ms, "a head sent byte by byte was cut short");
}

// Connections that come and go, some abruptly, while requests run: a response
// must never reach another connection, whichever descriptor it got.
void churn() {
    std::atomic<unsigned> count{0};
    Server server([&](const RequestHead& head, RequestBody&, ResponseWriter& writer, ConnectionClock::time_point) {
        const auto n = count.fetch_add(1, std::memory_order_relaxed);
        if (n % 7 == 0) before_blocking();
        if (n % 31 == 0) std::this_thread::sleep_for(300us);
        answer(writer, head.target);
    }, 3);
    std::vector<std::future<void>> clients;
    for (unsigned c = 0; c < 8; ++c) {
        clients.push_back(std::async(std::launch::async, [&, c] {
            std::minstd_rand random(c + 1);
            for (int i = 0; i < 1250; ++i) {
                const auto target = "/" + std::to_string(c) + "-" + std::to_string(i);
                Client client(server.port());
                switch (random() % 6) {
                case 0: // Gone before its answer.
                    client.send(get(target));
                    client.reset();
                    break;
                case 1:
                    client.send(get(target) + get(target + "x"));
                    client.reset();
                    break;
                case 2:
                    client.send(get(target, true));
                    check(client.rest() == ok(target, true), "a response crossed connections");
                    client.reset(); // Leaves no TIME_WAIT behind.
                    break;
                default:
                    client.ask(target, "churn");
                    client.reset();
                }
            }
        }));
    }
    for (auto& client : clients) client.get();
    server.wait_until([](const auto& stats) { return stats.connections == 0; }, "connections leaked");
}

void bounded_threads_and_slots() {
    ListenerLimits limits;
    limits.connections = 200;
    Server server(echo, 2, limits);
    {
        std::vector<Client> idle;
        for (int i = 0; i < 200; ++i) {
            idle.emplace_back(server.port());
            idle.back().ask("/" + std::to_string(i), "many connections");
        }
        const auto stats = server.stats();
        check(stats.connections == 200 && stats.threads <= 4, "idle connections hold threads");
        const Client over(server.port());
        check(over.rest().empty(), "a connection over S-4 was answered");
        server.wait_until([&](const auto&) { return server.refused == 1; }, "S-4 was not kept");
    }
    server.wait_until([](const auto& stats) { return stats.connections == 0; }, "closed connections were not released");
    const Client again(server.port());
    again.ask("/again", "S-4 slots were not released");
}

// The end of the reactor: requests that run are finished, everything else closes.
void shutdown() {
    std::latch running(2);
    std::atomic<int> done{0};
    std::optional<Server> server(std::in_place, [&](const RequestHead& head, RequestBody&, ResponseWriter& writer,
                                                    ConnectionClock::time_point) {
        if (head.target == "/detached") before_blocking();
        if (head.target != "/quick") {
            running.count_down();
            std::this_thread::sleep_for(100ms);
            ++done;
        }
        answer(writer, head.target);
    }, 2);
    const Client idle(server->port());
    idle.ask("/quick", "before the shutdown");
    const Client detached(server->port());
    const Client inline_run(server->port());
    detached.send(get("/detached"));
    inline_run.send(get("/inline"));
    running.wait();
    server.reset();
    check(done == 2, "the reactor ended before its requests");
    check(idle.rest().empty(), "an idle connection outlived the reactor");
    check(detached.rest() == ok("/detached") && inline_run.rest() == ok("/inline"), "a running request was cut off");
}

} // namespace

// With an argument, runs only the cases whose names contain it.
int main(int argc, char** argv) {
    ::signal(SIGPIPE, SIG_IGN);
    constexpr std::pair<string_view, void (*)()> cases[] = {
        {"keep-alive and pipelines", keep_alive_and_pipelines},
        {"pipeline fairness", pipeline_fairness},
        {"blocking and long requests", blocking_and_long_requests},
        {"many blocking requests", many_blocking_requests},
        {"request bodies", request_bodies},
        {"write backpressure", write_backpressure},
        {"failures and closes", failures_and_closes},
        {"head timeouts", head_timeouts},
        {"churn", churn},
        {"bounded threads and slots", bounded_threads_and_slots},
        {"shutdown", shutdown},
    };
    const string_view only = argc > 1 ? argv[1] : "";
    int failures = 0;
    for (const auto& [name, run] : cases) {
        if (name.find(only) == string_view::npos) continue;
        try {
            run();
        } catch (const std::exception& error) {
            std::cerr << name << ": " << error.what() << '\n';
            ++failures;
        }
    }
    return failures == 0 ? 0 : 1;
}
