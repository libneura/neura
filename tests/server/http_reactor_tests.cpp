// The event-loop server of src/server/http_reactor.hpp over loopback TCP. Most
// cases use one executor, so that a request that held up its loop would hold
// up every other connection.
#include "platform/blocking_hook.hpp"
#include "platform/socket.hpp"
#include "server/http_reactor.hpp"
#include "server/request_stack.hpp"

#include <arpa/inet.h>
#include <array>
#include <atomic>
#include <cerrno>
#include <csignal>
#include <cstdio>
#include <ctime>
#include <fcntl.h>
#include <fstream>
#include <future>
#include <iostream>
#include <latch>
#include <list>
#include <map>
#include <mutex>
#include <netinet/in.h>
#include <optional>
#include <poll.h>
#include <random>
#include <stdexcept>
#include <sys/eventfd.h>
#include <sys/resource.h>
#include <sys/socket.h>
#include <sys/wait.h>
#include <thread>
#include <utility>
#include <unistd.h>
#include <vector>

namespace {

using namespace neura::server::http;
using namespace std::chrono_literals;
using neura::platform::before_blocking;
using neura::platform::current_blocking_hook;
using neura::platform::last_socket_error;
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
    // `from` is the last byte of the client's address, 127.0.0.`from`.
    explicit Client(std::uint16_t port, int receive_buffer = 0, unsigned from = 1) : socket_(::socket(AF_INET, SOCK_STREAM | SOCK_CLOEXEC, 0)) {
        check(socket_ >= 0, "no client socket");
        const timeval timeout{10, 0};
        ::setsockopt(socket_, SOL_SOCKET, SO_RCVTIMEO, &timeout, sizeof timeout);
        ::setsockopt(socket_, SOL_SOCKET, SO_SNDTIMEO, &timeout, sizeof timeout);
        if (receive_buffer != 0) ::setsockopt(socket_, SOL_SOCKET, SO_RCVBUF, &receive_buffer, sizeof receive_buffer);
        sockaddr_in address{};
        address.sin_family = AF_INET;
        address.sin_addr.s_addr = htonl(INADDR_LOOPBACK - 1 + from);
        check(::bind(socket_, reinterpret_cast<const sockaddr*>(&address), sizeof address) == 0, "bind failed");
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

void answer(ResponseWriter& writer, string_view body, int status = 200) {
    if (writer.start(status, {}, body.size()) != StreamStatus::Ready) return;
    if (writer.write(body) != StreamStatus::Ready) return;
    (void)writer.finish();
}

// S-1, S-3 and S-16 as the server host keeps them, with every call counted.
class Limits final : public Admission {
public:
    Limits(std::size_t slots, std::size_t queue, std::size_t each) : slots_(slots), queue_(queue), each_(each) {}

    struct Counts {
        int received = 0, admitted = 0, waited = 0, refused = 0, withdrawn = 0, abandoned = 0;
        std::size_t running = 0, waiting = 0, in_flight = 0;
        std::size_t most_running = 0, most_waiting = 0, most_of_one = 0;
    };
    Counts counts() const {
        std::lock_guard lock(mutex_);
        auto counts = counts_;
        counts.running = running_;
        counts.waiting = queued_.size();
        counts.in_flight = in_flight_;
        return counts;
    }
    void received() override {
        std::lock_guard lock(mutex_);
        ++counts_.received;
        ++in_flight_;
    }
    void finished() {
        std::lock_guard lock(mutex_);
        check(in_flight_-- != 0, "a request ended twice");
    }
    std::optional<Verdict> admit(const RequestHead&, const string& peer, Waiter& waiter) override {
        std::lock_guard lock(mutex_);
        if (take(peer)) return Verdict::Admitted;
        if (queued_.size() >= queue_) {
            ++counts_.refused;
            return Verdict::Refused;
        }
        ++counts_.waited;
        queued_.push_back({&peer, &waiter});
        counts_.most_waiting = std::max(counts_.most_waiting, queued_.size());
        return std::nullopt;
    }
    bool withdraw(Waiter& waiter) override {
        std::lock_guard lock(mutex_);
        const bool waited = std::erase_if(queued_, [&](const auto& entry) { return entry.waiter == &waiter; }) != 0;
        counts_.withdrawn += waited;
        return waited;
    }
    void abandon(const string& peer, Verdict verdict) override {
        if (verdict == Verdict::Admitted) release(peer);
        finished();
        std::lock_guard lock(mutex_);
        ++counts_.abandoned;
    }
    void release(const string& peer) {
        std::lock_guard lock(mutex_);
        check(running_-- != 0 && held_[peer]-- != 0, "a slot was given back twice");
        for (auto entry = queued_.begin(); entry != queued_.end(); ++entry) {
            if (!take(*entry->peer)) continue;
            auto* const waiter = entry->waiter;
            queued_.erase(entry);
            waiter->decided(Verdict::Admitted);
            return;
        }
    }
    void refuse_all() { // A drain.
        std::lock_guard lock(mutex_);
        for (auto& entry : std::exchange(queued_, {})) entry.waiter->decided(Verdict::Refused);
    }
    template <typename Condition>
    void wait_until(Condition condition, string_view what) const {
        for (const auto end = ConnectionClock::now() + 10s; !condition(counts());) {
            check(ConnectionClock::now() < end, what);
            std::this_thread::sleep_for(200us);
        }
    }

private:
    struct Entry {
        const string* peer;
        Waiter* waiter;
    };
    bool take(const string& peer) {
        auto& held = held_[peer];
        if (running_ >= slots_ || held >= each_) return false;
        ++held;
        ++running_;
        ++counts_.admitted;
        counts_.most_running = std::max(counts_.most_running, running_);
        counts_.most_of_one = std::max(counts_.most_of_one, held);
        return true;
    }

    const std::size_t slots_, queue_, each_;
    mutable std::mutex mutex_;
    std::map<string, std::size_t> held_;
    std::list<Entry> queued_;
    std::size_t running_ = 0;
    std::size_t in_flight_ = 0;
    Counts counts_;
};

// Whether the servers give each request a stack: every case runs with and
// without, since the rules for a loop are the same.
bool request_stacks = false;

// A listener, its accept loop and a reactor, as the server host has them.
class Server {
public:
    explicit Server(Responder respond, std::size_t executors = 1, ListenerLimits limits = {},
                    Limits* admission = nullptr, std::chrono::microseconds stall_tick = 1ms)
        : listeners_(std::array{ListenEndpoint{"127.0.0.1", 0, std::nullopt}}, counted(limits, admission)),
          reactor_(std::in_place, Reactor::Options{executors, stall_tick, admission, request_stacks},
                   [respond = std::move(respond), admission](
                       const RequestHead& head, RequestBody& body, ResponseWriter& writer,
                       ConnectionClock::time_point deadline, const string& peer, Admission::Verdict verdict) {
                       check(peer.starts_with("127.0.0."), "wrong peer address");
                       if (admission == nullptr) {
                           check(verdict == Admission::Verdict::Handler, "a verdict without an admission");
                           return respond(head, body, writer, deadline);
                       }
                       if (verdict == Admission::Verdict::Refused) return answer(writer, "", 503);
                       if (verdict == Admission::Verdict::Handler) return answer(writer, "undecided");
                       struct Slot {
                           Limits& limits;
                           const string& peer;
                           ~Slot() { limits.release(peer); }
                       } slot{*admission, peer};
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
    static ListenerLimits counted(ListenerLimits limits, Limits* admission) {
        if (admission != nullptr) limits.http.response_finished = [admission] { admission->finished(); };
        return limits;
    }

    ListenerSet listeners_;
    std::optional<Reactor> reactor_;
    std::jthread accept_;
};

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

// A streamed body keeps its framing where the socket takes part of a piece:
// of the size line, the bytes or the line's end.
void streamed_backpressure() {
    std::vector<string> pieces;
    std::minstd_rand random(7);
    for (const std::size_t size : {1, 15, 16, 255, 256, 4096, 70'000, 3'000'000}) pieces.emplace_back(size, 'a');
    for (int i = 0; i < 3000; ++i) pieces.emplace_back(random() % 3000 + 1, static_cast<char>('b' + i % 20));
    string wanted = "HTTP/1.1 200 OK\r\nTransfer-Encoding: chunked\r\n\r\n";
    for (const auto& piece : pieces) {
        std::array<char, 24> line;
        const auto length = std::snprintf(line.data(), line.size(), "%zx\r\n", piece.size());
        wanted.append(line.data(), static_cast<std::size_t>(length)).append(piece).append("\r\n");
    }
    wanted += "0\r\n\r\n";
    Server server([&](const RequestHead&, RequestBody&, ResponseWriter& writer, ConnectionClock::time_point) {
        if (writer.start(200, {}, std::nullopt) != StreamStatus::Ready) return;
        for (const auto& piece : pieces) {
            if (writer.write(piece) != StreamStatus::Ready) return;
        }
        (void)writer.finish();
    });
    for (const int buffer : {0, 2048}) {
        const Client reader(server.port(), buffer);
        reader.send(get("/stream"));
        if (buffer != 0) std::this_thread::sleep_for(50ms);
        reader.expect(wanted, "a streamed response");
        reader.send(get("/stream"));
        reader.expect(wanted, "the next streamed response");
    }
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

    // A first byte late in that time does not begin it again.
    {
        const Client late(server.port());
        const auto opened = ConnectionClock::now();
        std::this_thread::sleep_for(120ms);
        late.send("G");
        check(late.rest().empty(), "a head begun late was answered");
        const auto waited = ConnectionClock::now() - opened;
        check(waited >= 190ms && waited < 310ms, "a head begun late was closed at the wrong time");
    }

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
// Idle connections hold no buffer; the loop lends its few to those with a
// request, and nothing of one connection is seen by the next that has it.
void lent_buffers() {
    ListenerLimits limits;
    limits.connections = 4096;
    // The whole request as the handler sees it.
    const Responder mirror = [](const RequestHead& head, RequestBody& body, ResponseWriter& writer,
                                ConnectionClock::time_point) {
        if (head.target == "/leave") return answer(writer, "left"); // Its body unread.
        string seen = head.method + " " + head.target;
        for (const auto& [name, value] : head.headers) seen += "|" + name + "=" + value;
        for (;;) {
            const auto piece = body.read();
            if (piece.status == RequestBody::Status::End) break;
            if (piece.status != RequestBody::Status::Data) return;
            seen += "|" + string(piece.data);
        }
        answer(writer, seen);
    };
    const auto plain = [&](const Client& client, string_view target) {
        client.send(get(target));
        client.expect(ok("GET " + string(target) + "|host=test"), "a request after another connection's");
    };

    Server server(mirror, 1, limits);
    {
        // Each of these leaves something in the one buffer in use: part of a
        // line, of a field, of a body, of a chunk, or a pipelined request.
        const string secret = "s3cret";
        const std::array<string, 6> left{
            "GET /" + secret,
            "GET / HTTP/1.1\r\nHost: " + secret + "\r\nX-Token: " + secret,
            "GET / HTTP/1.1\r\nHost: " + secret + "\r\nX-Token: " + secret + "\r\n\r",
            "POST /leave HTTP/1.1\r\nHost: test\r\nContent-Length: 90\r\n\r\n" + secret,
            "POST /leave HTTP/1.1\r\nHost: test\r\nTransfer-Encoding: chunked\r\n\r\n40\r\n" + secret,
            get("/a", true) + get("/" + secret) + secret,
        };
        const Client patient(server.port());
        for (const auto& bytes : left) {
            Client gone(server.port());
            gone.send(bytes);
            if (bytes.starts_with("POST")) gone.expect(ok("left"), "a body left unread");
            std::this_thread::sleep_for(5ms);
            gone.finish_writes();
            (void)gone.rest();
            plain(patient, "/next");
            const Client fresh(server.port());
            // A head in two parts, which the second part alone would not complete.
            fresh.send("GET /fresh HTTP/1.1\r\nHo");
            std::this_thread::sleep_for(1ms);
            plain(patient, "/between");
            fresh.send("st: test\r\n\r\n");
            fresh.expect(ok("GET /fresh|host=test"), "a head in two parts");
        }
        server.wait_until([](const auto& stats) { return stats.connections == 1; }, "a closed connection stayed");
        check(server.stats().exchanges <= 3, "connections one after another did not share a buffer");
    }

    // Many at once, each head and body in pieces between those of the others.
    std::vector<std::future<void>> threads;
    for (unsigned t = 0; t < 4; ++t) {
        threads.push_back(std::async(std::launch::async, [&, t] {
            std::minstd_rand random(t + 1);
            std::vector<Client> clients;
            for (int i = 0; i < 50; ++i) clients.emplace_back(server.port());
            for (int round = 0; round < 20; ++round) {
                std::vector<string> requests, answers;
                for (std::size_t i = 0; i < clients.size(); ++i) {
                    const string name = std::to_string(t) + "-" + std::to_string(i) + "-" + std::to_string(round);
                    const string body(random() % 40 + 1, static_cast<char>('a' + (i + t) % 26));
                    requests.push_back("POST /" + name + " HTTP/1.1\r\nHost: h" + name + "\r\nX-Name: " + name +
                                       "\r\nContent-Length: " + std::to_string(body.size()) + "\r\n\r\n" + body);
                    answers.push_back("POST /" + name + "|host=h" + name + "|x-name=" + name +
                                      "|content-length=" + std::to_string(body.size()) + "|");
                }
                std::vector<std::size_t> sent(clients.size());
                for (std::size_t open = clients.size(); open != 0;) {
                    const auto i = random() % clients.size();
                    const auto left = requests[i].size() - sent[i];
                    if (left == 0) continue;
                    // The body whole: its pieces would show in the answer.
                    const auto head = requests[i].find("\r\n\r\n") + 4;
                    const auto count = sent[i] >= head ? left : std::min<std::size_t>(random() % 60 + 1, head - sent[i]);
                    clients[i].send(string_view(requests[i]).substr(sent[i], count));
                    if ((sent[i] += count) == requests[i].size()) --open;
                }
                for (std::size_t i = 0; i < clients.size(); ++i) {
                    const auto body = requests[i].substr(requests[i].find("\r\n\r\n") + 4);
                    clients[i].expect(ok(answers[i] + body), "a request in pieces beside others");
                }
            }
        }));
    }
    for (auto& thread : threads) thread.get();

    // Idle ones hold none, and what a burst needed is freed.
    std::vector<Client> idle;
    for (int i = 0; i < 600; ++i) {
        idle.emplace_back(server.port());
        idle.back().send("GET /");
    }
    server.wait_until([](const auto& stats) { return stats.exchanges >= 600; }, "a begun head has no buffer");
    for (const auto& client : idle) client.send("i HTTP/1.1\r\nHost: test\r\n\r\n");
    for (const auto& client : idle) client.expect(ok("GET /i|host=test"), "one of a burst");
    server.wait_until([](const auto& stats) { return stats.exchanges <= 16; }, "idle connections kept buffers");
    check(server.stats().connections >= 600, "the idle connections are gone");
    for (const auto& client : idle) plain(client, "/again");
}

// A loop whose spare buffers are lent again while it frees them sleeps.
void lending_while_freeing() {
    constexpr std::size_t count = 400;
    ListenerLimits limits;
    limits.connections = 2 * count;
    Server server([](const RequestHead& head, RequestBody&, ResponseWriter& writer, ConnectionClock::time_point) {
        answer(writer, head.target);
    }, 1, limits);
    std::vector<Client> clients;
    for (std::size_t i = 0; i < count; ++i) clients.emplace_back(server.port());
    for (int round = 0; round < 3; ++round) {
        for (const auto& client : clients) client.send("GET /a HTTP/1.1\r\n");
        server.wait_until([](const auto& stats) { return stats.exchanges >= count; }, "too few buffers");
        for (const auto& client : clients) client.send("Host: test\r\n\r\n");
        for (const auto& client : clients) client.expect(ok("/a"), "in a burst");
        server.wait_until([](const auto& stats) { return stats.exchanges < count; }, "no buffer was freed");
        for (const auto& client : clients) client.send("GET /b HTTP/1.1\r\n"); // Each holds one again.
        server.wait_until([](const auto& stats) { return stats.exchanges >= count; }, "too few buffers");
        const auto used = [] {
            timespec time{};
            ::clock_gettime(CLOCK_PROCESS_CPUTIME_ID, &time);
            return std::chrono::seconds(time.tv_sec) + std::chrono::nanoseconds(time.tv_nsec);
        };
        const auto before = used();
        std::this_thread::sleep_for(300ms);
        check(used() - before < 100ms, "a loop with nothing to do ran");
        for (const auto& client : clients) client.send("Host: test\r\n\r\n");
        for (const auto& client : clients) client.expect(ok("/b"), "after the wait");
        server.wait_until([](const auto& stats) { return stats.exchanges <= 16; }, "buffers stayed after a burst");
    }
    // Some are lent while others are being freed: fewer are left than were to be freed.
    for (std::size_t some = 40; some < count; some += 24) {
        for (const auto& client : clients) client.send("GET /a HTTP/1.1\r\n");
        server.wait_until([](const auto& stats) { return stats.exchanges >= count; }, "too few buffers");
        for (const auto& client : clients) client.send("Host: test\r\n\r\n");
        for (const auto& client : clients) client.expect(ok("/a"), "in a burst");
        server.wait_until([](const auto& stats) { return stats.exchanges < count; }, "no buffer was freed");
        for (std::size_t i = 0; i < some; ++i) clients[i].send("GET /b HTTP/1.1\r\n");
        // The loop may still be reading these while it frees others, so the count has to stay there for a while. It
        // never comes back to `some` where more were freed than were spare.
        server.wait_until([&, since = ConnectionClock::now()](const auto& stats) mutable {
            const auto now = ConnectionClock::now();
            if (stats.exchanges < some || stats.exchanges > some + 16) since = now;
            return now - since >= 5ms;
        }, "buffers stayed beside others, or more were freed than were spare");
        for (std::size_t i = 0; i < some; ++i) clients[i].send("Host: test\r\n\r\n");
        for (std::size_t i = 0; i < some; ++i) clients[i].expect(ok("/b"), "beside the freeing");
        server.wait_until([](const auto& stats) { return stats.exchanges <= 16; }, "buffers stayed after a burst");
    }
}

#if defined(__SANITIZE_ADDRESS__) || defined(__SANITIZE_THREAD__)
#define NEURA_TEST_SANITIZED 1
#elif defined(__has_feature)
#if __has_feature(address_sanitizer) || __has_feature(thread_sanitizer) || __has_feature(memory_sanitizer)
#define NEURA_TEST_SANITIZED 1
#endif
#endif

// Of this process, its share of what it has mapped.
std::size_t resident_kib() {
    std::ifstream rollup("/proc/self/smaps_rollup");
    for (string line; std::getline(rollup, line);) {
        if (line.starts_with("Pss:")) return std::stoul(line.substr(4));
    }
    throw std::runtime_error("no resident size");
}

// Bursts of requests on connections that stay leave no more memory each time,
// though the loop has another thread for each.
void memory_after_bursts() {
    constexpr std::size_t count = 1200;
    rlimit files{};
    check(::getrlimit(RLIMIT_NOFILE, &files) == 0, "no descriptor limit");
    if (files.rlim_cur < 2 * count + 100) {
        files.rlim_cur = files.rlim_max;
        check(files.rlim_max >= 2 * count + 100 && ::setrlimit(RLIMIT_NOFILE, &files) == 0, "too few descriptors");
    }
    ListenerLimits limits;
    limits.connections = 2 * count;
    Server server([](const RequestHead& head, RequestBody&, ResponseWriter& writer, ConnectionClock::time_point) {
        if (head.target == "/long") std::this_thread::sleep_for(5ms); // The loop goes to another thread.
        answer(writer, head.target);
    }, 1, limits);
    std::vector<Client> clients;
    for (std::size_t i = 0; i < count; ++i) clients.emplace_back(server.port());
    server.wait_until([](const auto& stats) { return stats.connections == count; }, "not all connected");
    const auto start = resident_kib();
    const auto settled = [&] {
        server.wait_until([](const auto& stats) { return stats.exchanges <= 16; }, "buffers stayed after a burst");
        std::this_thread::sleep_for(30ms);
    };
    const string field = "X-Long: " + string(3000, 'x') + "\r\n\r\n";
    const auto burst = [&] {
        for (std::size_t i = 0; i < count; ++i) {
            clients[i].send(string("GET ") + (i == 0 ? "/long" : "/short") + " HTTP/1.1\r\nHost: test\r\n" + field);
        }
        for (std::size_t i = 0; i < count; ++i) clients[i].expect(ok(i == 0 ? "/long" : "/short"), "in a burst");
        settled();
    };
    burst();
    const auto before = resident_kib();
    for (int i = 0; i < 12; ++i) burst();
    const auto after = resident_kib();
    clients.clear();
    server.wait_until([](const auto& stats) { return stats.connections == 0; }, "a closed connection stayed");
    const auto closed = resident_kib();
#ifndef NEURA_TEST_SANITIZED // Those keep freed memory on purpose.
    const auto sizes = std::to_string(start) + ", " + std::to_string(before) + ", " + std::to_string(after) + ", " + std::to_string(closed) + " KiB";
    check(after < before + 8 * 1024 && closed < before + 8 * 1024, "memory grew with the bursts: " + sizes);
    check(before < start + 12 * 1024, "memory stayed after a burst: " + sizes);
#else
    (void)start, (void)before, (void)after, (void)closed;
#endif
}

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

const string refusal = "HTTP/1.1 503 Service Unavailable\r\nContent-Length: 0\r\n\r\n";

string post(string_view target, string_view framing) {
    return "POST " + string(target) + " HTTP/1.1\r\nHost: test\r\n" + string(framing) + "\r\n\r\n";
}

// Holds the requests for /hold until it is opened, and lists all in the order
// they began.
struct Gate {
    std::atomic<bool> open{false};
    std::atomic<int> held{0};
    std::mutex mutex;
    std::vector<string> begun;

    std::vector<string> served() {
        std::lock_guard lock(mutex);
        return begun;
    }
    Responder responder(bool blocks) {
        return [this, blocks](const RequestHead& head, RequestBody& body, ResponseWriter& writer,
                              ConnectionClock::time_point) {
            {
                std::lock_guard lock(mutex);
                begun.push_back(head.target);
            }
            if (head.target.starts_with("/hold")) {
                if (blocks) before_blocking();
                ++held;
                while (!open) std::this_thread::sleep_for(100us);
            }
            string text = head.target;
            for (;;) {
                const auto piece = body.read();
                if (piece.status != RequestBody::Status::Data) break;
                text += piece.data;
            }
            answer(writer, text);
        };
    }
};

// Requests that a client sends while its share of the slots is taken wait in
// S-3 or are refused as they arrive, and another address gets a slot.
void admission_limits() {
    Limits limits(3, 3, 2);
    Gate gate;
    Server server(gate.responder(true), 1, {}, &limits);
    std::vector<Client> flood;
    for (int i = 0; i < 9; ++i) {
        flood.emplace_back(server.port());
        flood.back().send(get("/hold" + std::to_string(i)));
        limits.wait_until([&](const auto& counts) { return counts.admitted + counts.waited + counts.refused == i + 1; },
                          "a request was not counted while others ran");
    }
    auto counts = limits.counts();
    check(counts.admitted == 2 && counts.waiting == 3 && counts.refused == 4, "wrong admissions for one address");
    check(counts.in_flight >= 5, "requests that wait are not in flight");
    for (int i = 5; i < 9; ++i) flood[static_cast<std::size_t>(i)].expect(refusal, "a request over S-3");
    const Client other(server.port(), 0, 2);
    other.ask("/other", "another address beside one at S-16");
    other.ask("/other2", "another address beside one at S-16, again");
    check(limits.counts().waiting == 3, "another address's requests changed the first one's");
    check(server.stats().threads <= 5, "a request that waits for a slot holds a thread");
    // One at a time, so that the order of service is that of the slots.
    gate.open = true;
    for (int i = 0; i < 5; ++i) {
        flood[static_cast<std::size_t>(i)].expect(ok("/hold" + std::to_string(i)), "an admitted request");
    }
    flood[8].ask("/after", "a connection after its refusal");
    limits.wait_until([](const auto& c) { return c.running == 0 && c.in_flight == 0; }, "a slot was not given back");
    counts = limits.counts();
    check(counts.most_running == 3 && counts.most_of_one == 2 && counts.most_waiting == 3, "a limit was passed");
    const std::vector<string> first{"/hold0", "/hold1", "/other", "/other2", "/hold2"};
    const auto served = gate.served();
    check(std::equal(first.begin(), first.end(), served.begin()), "wrong order of service");
}

// What is ready while the loop is busy: every request counts before the next
// one runs, and the addresses take turns.
void admission_of_queued_requests() {
    Limits limits(8, 4, 6);
    Gate gate;
    Server server(gate.responder(false), 1, {}, &limits, 1h); // No monitor: the gate holds the loop.
    std::vector<Client> flood;
    for (int i = 0; i < 20; ++i) flood.emplace_back(server.port());
    const Client other(server.port(), 0, 2);
    server.wait_until([](const auto& stats) { return stats.connections == 21; }, "connections were not adopted");
    flood[0].send(get("/hold"));
    while (gate.held == 0) std::this_thread::yield();
    for (int i = 1; i < 20; ++i) flood[static_cast<std::size_t>(i)].send(get("/" + std::to_string(i)));
    other.send(get("/other"));
    std::this_thread::sleep_for(20ms); // Delivered: loopback needs no time, a loaded machine might.
    gate.open = true;
    flood[0].expect(ok("/hold"), "the request that held the loop");
    other.expect(ok("/other"), "another address");
    for (std::size_t i = 1; i < 20; ++i) {
        // Six slots and four places were free when the loop came back.
        flood[i].expect(i <= 10 ? ok("/" + std::to_string(i)) : refusal, "a request of a burst");
    }
    limits.wait_until([](const auto& c) { return c.running == 0 && c.in_flight == 0; }, "a slot was not given back");
    const auto counts = limits.counts();
    check(counts.received == 21 && counts.refused == 9 && counts.waited == 4, "wrong admissions for a burst");
    check(counts.most_of_one == 6 && counts.most_running == 7, "wrong slots for a burst");
    const auto served = gate.served();
    check(served[1] == "/other" || served[2] == "/other", "a burst went before another address");
    for (std::size_t i = 1, at = 1; i <= 10; ++i, ++at) {
        if (served[at] == "/other") ++at;
        check(served[at] == "/" + std::to_string(i), "a burst was not served in order");
    }
}

// A request that arrives while the loop works through a burst from another
// address does not wait for the end of the burst.
void looks_during_a_burst() {
    std::atomic<bool> burst_sent{false};
    std::atomic<bool> at_third{false};
    std::atomic<bool> other_sent{false};
    std::mutex mutex;
    std::vector<string> served;
    Server server([&](const RequestHead& head, RequestBody&, ResponseWriter& writer, ConnectionClock::time_point) {
        {
            std::lock_guard lock(mutex);
            served.push_back(head.target);
        }
        if (head.target == "/0") while (!burst_sent) std::this_thread::sleep_for(100us);
        if (head.target == "/3") {
            at_third = true;
            while (!other_sent) std::this_thread::sleep_for(100us);
            std::this_thread::sleep_for(60ms); // Past the time after which the loop looks again.
        }
        answer(writer, head.target);
    }, 1, {}, nullptr, 200ms); // Longer than a request, or the monitor would take the loop.
    std::vector<Client> burst;
    for (int i = 0; i < 20; ++i) burst.emplace_back(server.port());
    const Client other(server.port(), 0, 2);
    server.wait_until([](const auto& stats) { return stats.connections == 21; }, "connections were not adopted");
    for (int i = 0; i < 20; ++i) burst[static_cast<std::size_t>(i)].send(get("/" + std::to_string(i)));
    burst_sent = true;
    while (!at_third) std::this_thread::sleep_for(100us);
    other.send(get("/other"));
    other_sent = true;
    other.expect(ok("/other"), "another address during a burst");
    for (int i = 0; i < 20; ++i) burst[static_cast<std::size_t>(i)].expect(ok("/" + std::to_string(i)), "a burst");
    std::lock_guard lock(mutex);
    const auto third = std::ranges::find(served, "/3");
    check(std::ranges::find(served, "/other") - third <= 2, "a request waited for the end of a burst");
}

// A request with a body asks for its slot when the body begins, and one whose
// wait or connection ends gives everything back.
void admission_of_bodies_and_ends() {
    Limits limits(1, 2, 1);
    Gate gate;
    ListenerLimits listener;
    listener.http.request_timeout = 700ms;
    std::optional<Server> server(std::in_place, gate.responder(true), 1, listener, &limits);
    const Client posts(server->port());
    const std::pair<string, string> bodies[] = {
        {post("/a", "Content-Length: 3") + "xyz", "/axyz"},
        {post("/b", "Transfer-Encoding: chunked") + "2\r\nxy\r\n1\r\nz\r\n0\r\n\r\n", "/bxyz"},
        {post("/c", "Transfer-Encoding: chunked") + "0\r\n\r\n", "/c"},
        {post("/d", "Content-Length: 0"), "/d"},
    };
    int admitted = 0;
    for (const auto& [wire, wanted] : bodies) {
        posts.send(wire);
        posts.expect(ok(wanted), "a body sent with its head");
        check(limits.counts().admitted == ++admitted, "a request whose body has begun was not admitted by its loop");
    }
    // Neither of these bodies has begun, so their handler has to ask.
    for (const char* wire : {"Content-Length: 1", "Transfer-Encoding: chunked"}) {
        const Client client(server->port());
        client.send(post("/e", wire));
        client.expect(ok("undecided").substr(0, 30), "a head without its body");
        check(limits.counts().admitted == admitted, "a head without its body took a slot");
    }
    const Client broken(server->port());
    broken.send(post("/f", "Transfer-Encoding: chunked") + "zz\r\n");
    (void)broken.rest();
    check(limits.counts().admitted == admitted, "a broken body took a slot");

    const Client holder(server->port());
    holder.send(get("/hold"));
    while (gate.held == 0) std::this_thread::yield();
    const Client late(server->port());
    const Client gone(server->port());
    late.send(get("/late"));
    gone.send(get("/gone") + get("/next"));
    limits.wait_until([](const auto& c) { return c.waiting == 2; }, "requests did not wait for the slot");
    late.expect(refusal, "a wait for a slot past S-8");
    gone.expect(refusal, "a second wait for a slot past S-8");
    limits.wait_until([](const auto& c) { return c.waiting == 1 || c.withdrawn == 3; }, "a wait past S-8 went on");
    limits.refuse_all();
    gone.expect(refusal, "a wait for a slot when the server drains");
    // The end of the reactor with two requests waiting, one of which gets the
    // slot of the last request that runs: the one the reactor comes to last,
    // so the other must not be left to get it from there.
    gone.send(get("/gone"));
    limits.wait_until([](const auto& c) { return c.waiting == 1; }, "a request did not wait for the slot");
    late.send(get("/late"));
    limits.wait_until([](const auto& c) { return c.waiting == 2; }, "requests did not wait for the slot");
    const auto opened = std::async(std::launch::async, [&] {
        std::this_thread::sleep_for(50ms);
        gate.open = true;
    });
    server.reset();
    const auto counts = limits.counts();
    check(counts.running == 0 && counts.waiting == 0 && counts.in_flight == 0, "the reactor left requests behind");
}

// Everything at once: no limit is passed and nothing is lost.
void admission_churn() {
    Limits limits(4, 6, 3);
    std::atomic<unsigned> count{0};
    std::optional<Server> server(std::in_place, [&](const RequestHead& head, RequestBody& body, ResponseWriter& writer,
                                                    ConnectionClock::time_point) {
        const auto n = count.fetch_add(1, std::memory_order_relaxed);
        if (n % 5 == 0) before_blocking();
        if (n % 11 == 0) std::this_thread::sleep_for(300us);
        if (n % 97 == 0) throw std::runtime_error("the handler failed on purpose");
        while (body.read().status == RequestBody::Status::Data) {}
        answer(writer, head.target);
    }, 3, ListenerLimits{}, &limits);
    std::vector<std::future<void>> clients;
    for (unsigned c = 0; c < 12; ++c) {
        clients.push_back(std::async(std::launch::async, [&, c] {
            std::minstd_rand random(c + 1);
            for (int i = 0; i < 400; ++i) {
                Client client(server->port(), 0, 1 + c % 3);
                switch (random() % 5) {
                case 0:
                    client.send(get("/gone") + get("/gone"));
                    break;
                case 1: // The 100 Continue often meets a closed connection.
                    client.send(post("/expect", "Expect: 100-continue\r\nContent-Length: 2") + "xy");
                    break;
                case 2:
                    client.send(post("/body", "Content-Length: 4") + "ab");
                    if (random() % 2) client.send("cd");
                    break;
                default:
                    client.send(get("/stays"));
                    (void)client.closed_within(1000ms);
                }
                client.reset();
            }
        }));
    }
    for (auto& client : clients) client.get();
    server->wait_until([](const auto& stats) { return stats.connections == 0; }, "connections leaked");
    limits.wait_until([](const auto& c) { return c.running == 0 && c.waiting == 0 && c.in_flight == 0; },
                      "a slot, a wait or a request was lost");
    const auto counts = limits.counts();
    check(counts.most_running <= 4 && counts.most_waiting <= 6 && counts.most_of_one <= 3, "a limit was passed");
}

// A loop that finds several requests behind a long one gives half to a loop
// that sleeps, whichever connections they came on.
void queued_requests_move() {
    Gate gate;
    std::array<std::atomic<int>, 2> stage{};
    Limits limits(16, 16, 16);
    Server server([&, respond = gate.responder(false)](const RequestHead& head, RequestBody& body, ResponseWriter& writer,
                                                       ConnectionClock::time_point deadline) {
        // Neither of these two ends before the other has begun.
        if (head.target == "/first" || head.target == "/second") {
            ++stage[head.target == "/first" ? 0 : 1];
            for (const auto end = ConnectionClock::now() + 5s; stage[0] == 0 || stage[1] == 0;) {
                if (ConnectionClock::now() > end) break;
            }
        }
        respond(head, body, writer, deadline);
    }, 2, {}, &limits, 1h); // Neither the monitor nor a long streak of work.
    std::vector<Client> clients;
    for (int i = 0; i < 6; ++i) {
        clients.emplace_back(server.port());
        clients.back().ask("/warm", "a first request"); // Every other one goes to the same loop.
    }
    clients[0].send(get("/hold"));
    while (gate.held == 0) std::this_thread::yield();
    clients[2].send(get("/first"));
    clients[4].send(get("/second") + get("/third"));
    std::this_thread::sleep_for(20ms);
    gate.open = true;
    clients[0].expect(ok("/hold"), "the request that held the loop");
    const auto start = ConnectionClock::now();
    clients[2].expect(ok("/first"), "one queued request");
    clients[4].expect(ok("/second") + ok("/third"), "the other queued request and its connection's next");
    check(ConnectionClock::now() - start < 4s, "two queued requests waited for one another");
    check(server.stats().moved == 1 && server.stats().connections == 6, "one of two queued requests did not move");
    for (const auto& client : clients) client.ask("/again", "after a move");
    limits.wait_until([](const auto& c) { return c.running == 0 && c.in_flight == 0; }, "a move lost a slot");
}

// Two loops, and all the busy connections on one of them: they spread, with
// neither a response lost nor two of a connection's requests at once.
void busy_loops_share() {
    std::atomic<int> running{0};
    std::atomic<int> most{0};
    std::atomic<bool> crossed{false};
    std::array<std::atomic<int>, 8> busy{};
    // Eight with 300 us requests put the loop behind. Two with 10 us requests do not, but never leave it a pause.
    for (const std::size_t active : {8, 2}) {
        const auto length = active == 2 ? 10us : 300us;
        const int pipelined = active == 2 ? 100 : 2;
        most = 0;
        Server server([&](const RequestHead& head, RequestBody&, ResponseWriter& writer, ConnectionClock::time_point) {
            if (head.target != "/warm") {
                auto& mine = busy[static_cast<std::size_t>(head.target[1] - '0')];
                if (mine++ != 0) crossed = true;
                const int now = ++running;
                for (int seen = most; now > seen && !most.compare_exchange_weak(seen, now);) {}
                for (const auto end = ConnectionClock::now() + length; ConnectionClock::now() < end;) {}
                --running;
                --mine;
            }
            answer(writer, head.target);
        }, 2, {}, nullptr, active == 2 ? 2ms : 100ms); // No request lasts a tick, so the monitor does not hide it.
        std::vector<Client> clients;
        for (std::size_t i = 0; i < 2 * active; ++i) {
            clients.emplace_back(server.port());
            clients.back().ask("/warm", "a first request"); // Every other one goes to the same loop.
        }
        std::vector<std::future<void>> senders;
        std::atomic<bool> done{false};
        for (std::size_t i = 0; i < active; ++i) {
            senders.push_back(std::async(std::launch::async, [&, i] {
                for (int n = 0; !done; ++n) {
                    string requests;
                    string answers;
                    for (int j = 0; j < pipelined; ++j) {
                        const auto name = "/" + std::to_string(i) + "-" + std::to_string(n) + "-" + std::to_string(j);
                        requests += get(name);
                        answers += ok(name);
                    }
                    clients[2 * i].send(requests);
                    clients[2 * i].expect(answers, "a request on a busy loop");
                }
            }));
        }
        string problem;
        try {
            server.wait_until([&](const auto& stats) { return stats.moved != 0 && most >= 2; },
                              "a busy loop kept its connections while another slept");
        } catch (const std::exception& error) {
            problem = error.what();
        }
        done = true;
        for (auto& sender : senders) sender.get();
        check(problem.empty(), problem);
        check(!crossed, "two requests of a connection ran at once");
        check(server.stats().connections == 2 * active, "a moved connection was miscounted");
        // Those that moved with their buffer give it back to the loop they went to.
        for (int round = 0; round < 2; ++round) {
            for (int i = round * 80; i < 80; ++i) clients.emplace_back(server.port());
            for (const auto& client : clients) client.send("GET /warm HTTP/1.1\r\n");
            server.wait_until([&](const auto& stats) { return stats.exchanges >= clients.size(); }, "too few buffers");
            for (const auto& client : clients) client.send("Host: test\r\n\r\n");
            for (const auto& client : clients) client.expect(ok("/warm"), "after a move");
            server.wait_until([](const auto& stats) { return stats.exchanges <= 2 * 16; }, "a buffer stayed after a move");
        }
    }
}

// -- Requests that wait without a thread --------------------------------------

using neura::platform::Waited;
using neura::platform::WaitPoint;
using neura::platform::wait_descriptor;
using neura::platform::DescriptorWait;
using neura::platform::wait_descriptors;

class Event {
public:
    Event() : descriptor_(::eventfd(0, EFD_CLOEXEC | EFD_NONBLOCK | EFD_SEMAPHORE)) { check(descriptor_ >= 0, "no event descriptor"); }
    Event(const Event&) = delete;
    Event& operator=(const Event&) = delete;
    ~Event() { ::close(descriptor_); }
    void add(std::uint64_t count = 1) const { check(::write(descriptor_, &count, sizeof count) == sizeof count, "eventfd"); }
    bool take() const {
        std::uint64_t count = 0;
        return ::read(descriptor_, &count, sizeof count) == sizeof count;
    }
    int get() const { return descriptor_; }

private:
    int descriptor_;
};

// As a provider waits: without a thread if the hook can, else on this one.
bool wait_for(int descriptor, short events, std::chrono::milliseconds time) {
    const auto until = ConnectionClock::now() + time;
    for (;;) {
        switch (wait_descriptor(descriptor, events, until)) {
        case Waited::Ready: return true;
        case Waited::TimedOut: return false;
        case Waited::NotHere: break;
        }
        before_blocking();
        pollfd entry{descriptor, events, 0};
        const auto left = std::chrono::ceil<std::chrono::milliseconds>(until - ConnectionClock::now()).count();
        const int ready = ::poll(&entry, 1, static_cast<int>(std::max<std::int64_t>(left, 0)));
        if (ready >= 0) return ready == 1;
    }
}

// glibc declares pthread_self() constant, so Clang may use the answer of one
// call for the next, also across a wait. The empty statement forbids it.
[[gnu::noinline]] std::thread::id this_thread() {
    __asm__ volatile("" ::: "memory");
    return std::this_thread::get_id();
}

// Many requests wait, each for a descriptor or for another, while one thread
// serves them and the rest.
void waits_without_threads() {
    constexpr int count = 60;
    const std::vector<Event> events(count);
    std::mutex mutex;
    WaitPoint point;
    bool open = false;
    Server server([&](const RequestHead& head, RequestBody&, ResponseWriter& writer, ConnectionClock::time_point) {
        if (head.target.starts_with("/event")) {
            const auto& event = events[static_cast<std::size_t>(std::stoi(head.target.substr(6)))];
            check(wait_for(event.get(), POLLIN, 10s) && event.take(), "a wait for a descriptor timed out");
        } else if (head.target == "/point") {
            std::unique_lock lock(mutex);
            while (!open) point.wait_until(lock, ConnectionClock::now() + 10s);
        } else if (head.target == "/open") {
            std::lock_guard lock(mutex);
            open = true;
            point.notify();
        }
        answer(writer, head.target);
    });
    std::vector<Client> clients;
    const auto suspended = server.stats().suspended;
    for (int i = 0; i < count; ++i) {
        clients.emplace_back(server.port());
        clients.back().send(get("/event" + std::to_string(i)) + get("/after"));
    }
    const Client parked(server.port());
    parked.send(get("/point"));
    server.wait_until([&](const auto& stats) { return stats.suspended == suspended + count + 1; }, "the requests did not wait");
    const Client other(server.port());
    for (int i = 0; i < 20; ++i) other.ask("/other", "beside waiting requests");
    // The monitor may take the loop for a slow machine's long request, once or twice.
    check(server.stats().threads <= 4 && server.stats().handed_over == 0, "waiting requests hold threads");
    other.ask("/open", "a request that ends another's wait");
    parked.expect(ok("/point"), "a request that another has woken");
    for (const auto& event : events) event.add();
    for (int i = 0; i < count; ++i) {
        clients[static_cast<std::size_t>(i)].expect(ok("/event" + std::to_string(i)) + ok("/after"), "a request that waited");
    }
    other.ask("/other", "after the waits");
    check(server.stats().handed_over == 0, "a wait gave its loop away");
}

// Requests that go on again and again, more of them than a round has time for,
// do not keep a new one from beginning.
void new_requests_beside_resumed_ones() {
    const std::vector<Event> always(12); // One each, as each has a connection to a server.
    for (const auto& event : always) event.add();
    std::atomic<bool> stop{false};
    std::atomic<int> ran_out{0};
    std::atomic<int> busy{0};
    Server server([&](const RequestHead& head, RequestBody&, ResponseWriter& writer, ConnectionClock::time_point) {
        if (head.target == "/many") {
            const auto& event = always[static_cast<std::size_t>(busy++)];
            const auto end = ConnectionClock::now() + 5s;
            while (!stop) {
                const auto now = ConnectionClock::now();
                if (now > end) {
                    ++ran_out;
                    break;
                }
                while (ConnectionClock::now() < now + 100us) {}
                check(wait_for(event.get(), POLLIN, 5s), "a wait for what is there timed out");
            }
        }
        answer(writer, head.target);
    });
    const Client other(server.port());
    other.ask("/warm", "a first request");
    std::vector<Client> many;
    for (std::size_t i = 0; i < always.size(); ++i) {
        many.emplace_back(server.port());
        many.back().send(get("/many"));
    }
    server.wait_until([&](const auto&) { return busy >= 6; }, "the requests did not begin");
    for (int i = 0; i < 20; ++i) other.ask("/other", "beside requests that go on again and again");
    check(ran_out == 0, "a new request began only when those before it had ended");
    stop = true;
    for (const auto& client : many) client.expect(ok("/many"), "a request of many waits");
}

// A wait ends at its time, also while another request holds the loop, and
// neither a descriptor that has timed out nor a new one with its number
// reaches the wrong request.
void timeouts_without_threads() {
    std::atomic<bool> stop{false};
    Server server([&](const RequestHead& head, RequestBody&, ResponseWriter& writer, ConnectionClock::time_point) {
        if (head.target == "/busy") {
            const auto end = ConnectionClock::now() + 5s;
            while (!stop && ConnectionClock::now() < end) {}
        } else if (head.target == "/late") {
            const Event never;
            const auto start = ConnectionClock::now();
            check(!wait_for(never.get(), POLLIN, 60ms), "a wait was ready without an event");
            const auto took = ConnectionClock::now() - start;
            check(took >= 59ms && took < 2s, "a wait ended at the wrong time");
            std::mutex mutex;
            WaitPoint point;
            std::unique_lock lock(mutex);
            const auto parked = ConnectionClock::now();
            while (ConnectionClock::now() < parked + 30ms) point.wait_until(lock, parked + 30ms);
            check(ConnectionClock::now() < parked + 2s, "a wait for another thread ended at the wrong time");
            never.add();
            check(wait_for(never.get(), POLLIN, 2s), "a descriptor that had timed out was not waited for again");
        } else if (head.target == "/again") {
            for (int i = 0; i < 200; ++i) {
                const Event event;
                if (i % 2 == 0) event.add();
                check(wait_for(event.get(), POLLIN, i % 2 == 0 ? 2000ms : 1ms) == (i % 2 == 0), "a descriptor's number confused its waits");
            }
        } else if (head.target == "/closed") {
            check(wait_descriptor(1 << 20, POLLIN, ConnectionClock::now() + 5s) == Waited::NotHere, "a wait for no descriptor");
        }
        answer(writer, head.target);
    });
    const Client late(server.port());
    const Client busy(server.port());
    const Client again(server.port());
    late.ask("/late", "a wait that times out");
    late.send(get("/late"));
    server.wait_until([](const auto& stats) { return stats.suspended >= 4; }, "the request did not wait");
    busy.send(get("/busy"));
    late.expect(ok("/late"), "a wait that times out beside a long request");
    stop = true;
    busy.expect(ok("/busy"), "the long request");
    again.ask("/again", "descriptors that are used again");
    again.ask("/closed", "a descriptor that is not open");
}

// A request waits for any of several descriptors, or for the time alone. Those
// that did not end a wait may report later: neither the next wait of one kind
// nor the next request of the connection takes that for its own.
void waits_for_several() {
    std::vector<Event> events(6);
    std::atomic<std::uint64_t> woken{0};
    const auto any = [&](std::span<const DescriptorWait> waits, std::chrono::milliseconds time) {
        const auto result = wait_descriptors(waits, ConnectionClock::now() + time);
        ++woken;
        return result;
    };
    Server server([&](const RequestHead& head, RequestBody&, ResponseWriter& writer, ConnectionClock::time_point) {
        std::string seen;
        if (head.target == "/any" || head.target == "/fresh") {
            // The hint that a descriptor is new is wrong from the second wait on, and may be from the first.
            const bool fresh = head.target == "/fresh";
            std::vector<DescriptorWait> waits;
            for (const auto& event : events) waits.push_back({event.get(), POLLIN, fresh});
            const auto end = ConnectionClock::now() + 10s;
            while (seen.size() < events.size() && ConnectionClock::now() < end) {
                check(any(waits, 10s) == Waited::Ready, "a wait for several descriptors timed out");
                for (std::size_t i = 0; i < events.size(); ++i) {
                    if (events[i].take()) seen += static_cast<char>('0' + i);
                }
            }
        } else if (head.target == "/late") {
            const Event first, second;
            const std::array waits{DescriptorWait{first.get(), POLLIN}, DescriptorWait{second.get(), POLLIN}};
            const auto start = ConnectionClock::now();
            check(any(waits, 30ms) == Waited::TimedOut, "a wait for several was ready without an event");
            check(any({}, 30ms) == Waited::TimedOut, "a wait for the time alone was ready");
            const auto took = ConnectionClock::now() - start;
            check(took >= 58ms && took < 3s, "a wait for several ended at the wrong time");
            first.add();
            second.add();
            check(any(waits, 5s) == Waited::Ready, "descriptors that had timed out were not waited for again");
        } else if (head.target == "/stale") {
            // The second of two reports while the request waits for another descriptor alone.
            const Event first, second, other;
            const std::array waits{DescriptorWait{first.get(), POLLIN}, DescriptorWait{second.get(), POLLIN}};
            first.add();
            check(any(waits, 5s) == Waited::Ready, "a wait for one of two timed out");
            second.add();
            check(!wait_for(other.get(), POLLIN, 30ms), "a wait for one descriptor took another's event");
        } else if (head.target == "/closed") {
            const Event open;
            const std::array waits{DescriptorWait{open.get(), POLLIN}, DescriptorWait{1 << 20, POLLIN}};
            check(any(waits, 5s) == Waited::NotHere, "a wait for several with no descriptor");
            const std::array fresh{DescriptorWait{open.get(), POLLIN, true}, DescriptorWait{1 << 20, POLLIN, true}};
            check(any(fresh, 5s) == Waited::NotHere, "a wait for several new ones with no descriptor");
            open.add();
            check(wait_for(open.get(), POLLIN, 5s), "a descriptor whose wait had failed");
        } else if (head.target == "/thread") {
            before_blocking();
            check(any({}, 5s) == Waited::NotHere, "a wait took a thread's request away");
        }
        answer(writer, head.target + seen);
    });
    const Client client(server.port());
    const Client other(server.port());
    for (const std::string target : {"/any", "/fresh"}) {
        client.send(get(target) + get("/after"));
        std::string expected = target;
        for (const int next : {4, 0, 5, 1, 3, 2}) {
            const auto before = woken.load();
            events[static_cast<std::size_t>(next)].add();
            server.wait_until([&](const auto&) { return woken > before; }, "an event did not end the wait");
            other.ask("/other", "beside a wait for several");
            expected += std::to_string(next);
        }
        client.expect(ok(expected) + ok("/after"), "a wait for several");
    }
    check(server.stats().handed_over == 0, "a wait for several gave its loop away");
    for (int round = 0; round < 5; ++round) {
        for (const char* target : {"/late", "/stale", "/closed", "/other"}) client.ask(target, "waits for several");
    }
    client.ask("/thread", "a wait for several after blocking");
}

// A descriptor of an earlier wait reports when its connection is idle and the
// buffer and run state it had serve another connection's wait. After a wait
// that timed out nothing is watched any more; after one that another
// descriptor ended, the rest still are.
void late_reports() {
    std::vector<Event> earlier(4);
    const Event own;
    std::atomic<int> woken{0};
    const Responder respond = [&](const RequestHead& head, RequestBody&, ResponseWriter& writer, ConnectionClock::time_point) {
        if (head.target == "/earlier") {
            const std::array timed_out{DescriptorWait{earlier[0].get(), POLLIN}, DescriptorWait{earlier[1].get(), POLLIN}};
            check(wait_descriptors(timed_out, ConnectionClock::now() + 20ms) == Waited::TimedOut, "a wait without an event was ready");
            const Event ready;
            ready.add();
            const std::array ended{DescriptorWait{ready.get(), POLLIN}, DescriptorWait{earlier[2].get(), POLLIN},
                                   DescriptorWait{earlier[3].get(), POLLIN}};
            check(wait_descriptors(ended, ConnectionClock::now() + 5s) == Waited::Ready, "a wait with an event timed out");
        } else if (head.target == "/several" || head.target == "/one") {
            const Event silent;
            const std::array waits{DescriptorWait{own.get(), POLLIN}, DescriptorWait{silent.get(), POLLIN}};
            const auto how = head.target == "/one" ? wait_descriptor(own.get(), POLLIN, ConnectionClock::now() + 10s)
                                                   : wait_descriptors(waits, ConnectionClock::now() + 10s);
            ++woken;
            check(how == Waited::Ready && own.take(), "a wait ended without its event");
        }
        answer(writer, head.target);
    };
    for (const char* target : {"/several", "/one"}) {
        // Until the second connection has had the first one's buffer, which that gives back once it has been idle for a while.
        bool shared = false;
        for (auto idle = 300ms; !shared && idle < 5s; idle *= 2) {
            Server server(respond);
            const Client first(server.port());
            const Client second(server.port());
            first.ask("/earlier", "a request of two waits for several");
            std::this_thread::sleep_for(idle);
            const auto suspended = server.stats().suspended;
            woken = 0;
            second.send(get(target));
            server.wait_until([&](const auto& stats) { return stats.suspended > suspended; }, "the request did not wait");
            shared = server.stats().exchanges == 1;
            for (const auto& event : earlier) event.add();
            std::this_thread::sleep_for(20ms);
            check(woken == 0, "an earlier wait's event ended another connection's wait");
            own.add();
            second.expect(ok(target), "a wait beside an earlier one's events");
            for (auto& event : earlier) check(event.take(), "an event was taken");
            first.ask("/after", "after a late event");
        }
        check(shared, "the connections did not share a buffer");
    }
}

// Requests take turns on a stack each while their exceptions are thrown, held
// and rethrown; what the C++ runtime keeps for a thread must follow them.
struct Unwinding {
    const Event& event;
    int& seen;
    ~Unwinding() {
        seen = std::uncaught_exceptions();
        (void)wait_for(event.get(), POLLIN, 3ms);
        if (std::uncaught_exceptions() != seen) seen = -1;
    }
};
void exceptions_across_waits() {
    std::atomic<int> moved{0};
    Server server([&](const RequestHead& head, RequestBody&, ResponseWriter& writer, ConnectionClock::time_point) {
        if (head.target.starts_with("/spin")) {
            const auto end = ConnectionClock::now() + 5ms; // The monitor takes the loop.
            while (ConnectionClock::now() < end) {}
        }
        const Event never;
        const auto thread = this_thread();
        string caught;
        int seen = 0;
        try {
            try {
                const Unwinding unwinding{never, seen};
                throw std::runtime_error(head.target);
            } catch (const std::exception& error) {
                (void)wait_for(never.get(), POLLIN, 2ms);
                try {
                    throw std::logic_error(head.target + "!");
                } catch (const std::logic_error& inner) {
                    (void)wait_for(never.get(), POLLIN, 1ms);
                    check(inner.what() == head.target + "!", "an inner exception changed");
                }
                check(error.what() == head.target, "a caught exception changed");
                throw;
            }
        } catch (const std::exception& error) {
            caught = error.what();
        }
        check(std::uncaught_exceptions() == 0 && std::current_exception() == nullptr, "an exception was left behind");
        if (seen != 1) caught += " in flight: " + std::to_string(seen);
        if (this_thread() != thread) ++moved;
        answer(writer, caught);
    }, 2);
    std::vector<std::future<void>> clients;
    for (int c = 0; c < 12; ++c) {
        clients.push_back(std::async(std::launch::async, [&, c] {
            const Client client(server.port());
            for (int i = 0; i < 40; ++i) {
                client.ask((i % 10 == c % 10 ? "/spin" : "/") + std::to_string(c) + "-" + std::to_string(i), "an exception across a wait");
            }
        }));
    }
    for (auto& client : clients) client.get();
    if (request_stacks) check(moved > 0, "no request changed its thread, so the case showed nothing");
}

// What belongs to a thread is asked for anew after a wait: errno and the
// thread's hook, by the functions that a request's code uses for them. One
// that kept the address of either would read another thread's.
void thread_state_across_waits() {
    std::atomic<int> requests{0};
    std::atomic<int> moved{0};
    Server server([&](const RequestHead& head, RequestBody&, ResponseWriter& writer, ConnectionClock::time_point) {
        if (requests++ % 10 == 0) {
            const auto end = ConnectionClock::now() + 5ms; // The monitor takes the loop.
            while (ConnectionClock::now() < end) {}
        }
        const Event never;
        auto* const hook = current_blocking_hook();
        string wrong;
        for (int i = 0; i < 4; ++i) {
            const auto thread = this_thread();
            (void)::close(-1);
            if (last_socket_error().code != EBADF) wrong += " errno before a wait";
            (void)wait_for(never.get(), POLLIN, 1ms);
            const int none = ::open("/dev/null/none", O_RDONLY);
            if (last_socket_error().code != ENOTDIR || none != -1) wrong += " errno after a wait";
            if (current_blocking_hook() != hook) wrong += " hook after a wait";
            if (this_thread() != thread) ++moved;
        }
        answer(writer, head.target + wrong);
    }, 2);
    std::vector<std::future<void>> clients;
    for (int c = 0; c < 12; ++c) {
        clients.push_back(std::async(std::launch::async, [&, c] {
            const Client client(server.port());
            for (int i = 0; i < 40; ++i) client.ask("/" + std::to_string(c) + "-" + std::to_string(i), "a thread's state across a wait");
        }));
    }
    for (auto& client : clients) client.get();
    if (request_stacks) check(moved > 0, "no request changed its thread, so the case showed nothing");
}

// After before_blocking() a request keeps its thread, whatever it waits for.
void waits_after_blocking() {
    Server server([&](const RequestHead& head, RequestBody&, ResponseWriter& writer, ConnectionClock::time_point) {
        const Event never;
        (void)wait_for(never.get(), POLLIN, 1ms);
        const auto thread = this_thread();
        before_blocking();
        for (int i = 0; i < 5; ++i) {
            check(wait_descriptor(never.get(), POLLIN, ConnectionClock::now()) == Waited::NotHere, "a wait took a thread's request away");
            (void)wait_for(never.get(), POLLIN, 1ms);
        }
        check(this_thread() == thread, "a request left the thread that it had asked for");
        answer(writer, head.target);
    });
    std::vector<Client> clients;
    for (int i = 0; i < 10; ++i) clients.emplace_back(server.port());
    for (int round = 0; round < 10; ++round) {
        for (const auto& client : clients) client.send(get("/keep"));
        for (const auto& client : clients) client.expect(ok("/keep"), "a request that keeps its thread");
    }
}

// Requests on several loops hand one another a token, as those that wait for
// a pool's connection do, with time limits that end at about the same time.
void handing_over_between_requests() {
    struct Waiter {
        WaitPoint wake;
        bool given = false;
    };
    std::mutex mutex;
    std::list<Waiter*> waiting;
    int tokens = 3;
    int most = 0, held = 0;
    std::atomic<int> late{0};
    const auto take = [&](std::chrono::microseconds time) {
        const auto until = ConnectionClock::now() + time;
        std::unique_lock lock(mutex);
        Waiter self;
        if (tokens > 0) {
            --tokens;
        } else {
            const auto place = waiting.insert(waiting.end(), &self);
            while (!self.given && ConnectionClock::now() < until) self.wake.wait_until(lock, until);
            if (!self.given) {
                waiting.erase(place);
                return false;
            }
        }
        most = std::max(most, ++held);
        return true;
    };
    const auto give = [&] {
        std::lock_guard lock(mutex);
        --held;
        if (waiting.empty()) {
            ++tokens;
            return;
        }
        auto& next = *waiting.front();
        waiting.pop_front();
        next.given = true;
        next.wake.notify();
    };
    Server server([&](const RequestHead& head, RequestBody&, ResponseWriter& writer, ConnectionClock::time_point) {
        const Event never;
        std::minstd_rand random(static_cast<unsigned>(std::hash<string>{}(head.target)) | 1);
        for (int i = 0; i < 3; ++i) {
            if (!take(std::chrono::microseconds(500 + random() % 3000))) {
                ++late;
                continue;
            }
            if (random() % 2 == 0) (void)wait_for(never.get(), POLLIN, std::chrono::milliseconds(random() % 2));
            if (random() % 40 == 0) before_blocking();
            give();
        }
        answer(writer, head.target);
    }, 3);
    std::vector<std::future<void>> clients;
    for (int c = 0; c < 24; ++c) {
        clients.push_back(std::async(std::launch::async, [&, c] {
            const Client client(server.port());
            for (int i = 0; i < 150; ++i) client.ask("/" + std::to_string(c) + "-" + std::to_string(i), "a request that hands over");
        }));
    }
    for (auto& client : clients) client.get();
    std::lock_guard lock(mutex);
    check(tokens == 3 && held == 0 && most <= 3 && waiting.empty(), "tokens were lost or given twice");
}

// Clients that leave while their requests wait, and the end of the reactor
// with requests that wait, are told to by another request, or run.
void ends_during_waits() {
    std::atomic<int> done{0};
    std::atomic<int> begun{0};
    std::array<Event, 30> events;
    std::optional<Server> server(std::in_place, [&](const RequestHead& head, RequestBody&, ResponseWriter& writer,
                                                    ConnectionClock::time_point) {
        if (head.target != "/quick") {
            const auto& event = events[static_cast<std::size_t>(begun++)];
            if (head.target == "/long") {
                const auto end = ConnectionClock::now() + 150ms;
                while (ConnectionClock::now() < end) {}
            }
            if (head.target == "/thread") before_blocking();
            (void)wait_for(event.get(), POLLIN, head.target == "/event" ? 10000ms : 100ms);
            (void)wait_for(event.get(), POLLOUT, 100ms);
            ++done;
        }
        answer(writer, head.target);
    }, 2);
    const Client other(server->port());
    for (int i = 0; i < 10; ++i) {
        Client gone(server->port());
        gone.send(get("/time"));
        while (begun <= i) std::this_thread::sleep_for(100us);
        if (i % 2 == 0) gone.reset();
        else gone.finish_writes();
        other.ask("/quick", "beside a client that has left");
    }
    server->wait_until([&](const auto& stats) { return done == 10 && stats.connections == 1; }, "a client that left kept its connection");
    std::vector<Client> clients;
    const std::array<string, 4> targets{"/event", "/time", "/thread", "/long"};
    for (int i = 0; i < 20; ++i) {
        clients.emplace_back(server->port());
        clients.back().send(get(targets[static_cast<std::size_t>(i) % 4]));
    }
    while (begun < 30) std::this_thread::sleep_for(100us);
    std::jthread later([&] {
        std::this_thread::sleep_for(50ms);
        for (const auto& event : events) event.add();
    });
    server.reset();
    check(done == 30, "the reactor ended before its requests");
    for (int i = 0; i < 20; ++i) check(clients[static_cast<std::size_t>(i)].rest() == ok(targets[static_cast<std::size_t>(i) % 4]), "a waiting request was cut off");
}

[[gnu::noinline]] std::size_t recurse(std::size_t depth) {
    volatile char frame[4096];
    frame[0] = static_cast<char>(depth);
    return depth == 0 ? 0 : recurse(depth - 1) + 1 + static_cast<std::size_t>(frame[0] - static_cast<char>(depth));
}

// A stack of its own is as deep as a thread's, and ends in a guard.
void deep_stacks() {
    pthread_attr_t attributes;
    std::size_t size = 0;
    check(::pthread_attr_init(&attributes) == 0 && ::pthread_attr_getstacksize(&attributes, &size) == 0, "no stack size");
    ::pthread_attr_destroy(&attributes);
    const auto depth = size * 5 / 8 / 4300; // Of frames of a little over 4 KiB; the sanitizers' are larger.
    Server server([&](const RequestHead& head, RequestBody&, ResponseWriter& writer, ConnectionClock::time_point) {
        const Event never;
        (void)wait_for(never.get(), POLLIN, 1ms);
        check(recurse(depth) == depth, "wrong depth");
        answer(writer, head.target);
    });
    const Client client(server.port());
    for (int i = 0; i < 3; ++i) client.ask("/deep", "a deep request");
    if (!request_stacks) return;
    const auto child = ::fork();
    check(child >= 0, "fork failed");
    if (child == 0) {
        const rlimit none{0, 0};
        ::setrlimit(RLIMIT_CORE, &none);
        ::close(2);
        RequestStack stack;
        stack.prepare([](void* size) noexcept { (void)recurse(*static_cast<std::size_t*>(size)); }, &size); // 4 KiB times the size.
        (void)stack.resume();
        ::_exit(0);
    }
    int status = 0;
    check(::waitpid(child, &status, 0) == child, "waitpid failed");
    check(!(WIFEXITED(status) && WEXITSTATUS(status) == 0), "a request ran past the end of its stack");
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
        {"streamed backpressure", streamed_backpressure},
        {"failures and closes", failures_and_closes},
        {"head timeouts", head_timeouts},
        {"lent buffers", lent_buffers},
        {"lending while freeing", lending_while_freeing},
        {"memory after bursts", memory_after_bursts},
        {"churn", churn},
        {"bounded threads and slots", bounded_threads_and_slots},
        {"shutdown", shutdown},
        {"admission limits", admission_limits},
        {"admission of queued requests", admission_of_queued_requests},
        {"looks during a burst", looks_during_a_burst},
        {"admission of bodies and ends", admission_of_bodies_and_ends},
        {"admission churn", admission_churn},
        {"queued requests move", queued_requests_move},
        {"busy loops share", busy_loops_share},
        {"waits without threads", waits_without_threads},
        {"new requests beside resumed ones", new_requests_beside_resumed_ones},
        {"timeouts without threads", timeouts_without_threads},
        {"waits for several", waits_for_several},
        {"late reports", late_reports},
        {"exceptions across waits", exceptions_across_waits},
        {"thread state across waits", thread_state_across_waits},
        {"waits after blocking", waits_after_blocking},
        {"handing over between requests", handing_over_between_requests},
        {"ends during waits", ends_during_waits},
        {"deep stacks", deep_stacks},
    };
    const string_view only = argc > 1 ? argv[1] : "";
    int failures = 0;
    for (const bool stacks : {false, true}) {
        if (stacks && !RequestStack::supported()) break;
        request_stacks = stacks;
        for (const auto& [name, run] : cases) {
            if (name.find(only) == string_view::npos) continue;
            // These are about the loop that is not given away.
            if (!stacks && (name == "waits without threads" || name == "timeouts without threads" ||
                            name == "waits for several" || name == "late reports")) continue;
            try {
                run();
            } catch (const std::exception& error) {
                std::cerr << name << (stacks ? " (request stacks)" : "") << ": " << error.what() << '\n';
                ++failures;
            }
        }
    }
    return failures == 0 ? 0 : 1;
}
